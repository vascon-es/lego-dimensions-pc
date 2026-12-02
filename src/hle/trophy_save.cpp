#include "trophy_save.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace hle::trophy {
namespace {

using Bytes = std::span<const uint8_t>;
using Keys = std::unordered_set<uint32_t>;

// O save guarda os nomes pelo mesmo FNV-1 em maiúsculas do motor.
constexpr uint32_t SaveKey(std::string_view name, uint32_t hash = 0x811c9dc5) {
    for (unsigned char c : name) {
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        hash = (hash * 0x01000193) ^ c;
    }
    return hash;
}

uint32_t U32(Bytes bytes, size_t offset) {
    return uint32_t{bytes[offset]} | (uint32_t{bytes[offset + 1]} << 8) |
           (uint32_t{bytes[offset + 2]} << 16) | (uint32_t{bytes[offset + 3]} << 24);
}

uint32_t Checksum(Bytes bytes) {
    uint32_t hash = 0xffffffff;
    for (uint8_t byte : bytes) hash = (hash * 0x01000193) ^ byte;
    return ~hash;
}

constexpr uint32_t kDefault = SaveKey("Default");
constexpr uint32_t kComplete = SaveKey("Complete");
constexpr uint32_t kCollected = SaveKey("Collected");
constexpr uint32_t kBeenTo = SaveKey("BeenTo");
constexpr uint32_t kStory = SaveKey("StoryComplete");
constexpr uint32_t kCheckpoints = SaveKey("Checkpoints");
constexpr uint32_t kGoldBricks = SaveKey("GoldBricks");
constexpr uint32_t kMinikits = SaveKey("Minikits");
constexpr uint32_t kRaces = SaveKey("CheckpointRace");
constexpr uint32_t kQuest = SaveKey("Quest");
constexpr uint32_t kRenovation = SaveKey("HubRenovation");
constexpr uint32_t kTrueHero = SaveKey("TrueHero");

class SaveFile {
public:
    bool Read(const std::filesystem::path& path, bool dlc) {
        constexpr size_t kHeaderSize = 24;
        constexpr size_t kMaxSize = 1024 * 1024;
        const size_t preamble = dlc ? 8 : 0x440;
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const auto length = file.tellg();
        if (length < static_cast<std::streamoff>(kHeaderSize + preamble + 12) ||
            length > static_cast<std::streamoff>(kMaxSize)) {
            return false;
        }
        m_bytes.resize(static_cast<size_t>(length));
        if (!file.seekg(0).read(reinterpret_cast<char*>(m_bytes.data()), length)) return false;

        const Bytes bytes(m_bytes);
        const Bytes payload = bytes.subspan(kHeaderSize);
        if (U32(bytes, 0) != 13 || U32(bytes, 4) != Checksum(bytes.first(4)) ||
            U32(bytes, 8) != 0 || U32(bytes, 12) != 0x502c3f10 ||
            U32(bytes, 20) != payload.size() || U32(payload, preamble) != 0x4dee7e53 ||
            U32(bytes, 16) != Checksum(payload) ||
            !std::ranges::all_of(payload.first(preamble), [](uint8_t byte) { return byte == 0; })) {
            return false;
        }
        const auto version = U32(payload, preamble + 4);
        if (dlc ? (version != 20 && version != 21) : version != 28) return false;

        // Os blocos repetem a chave depois do corpo e terminam com uma sentinela.
        for (size_t pos = kHeaderSize + preamble + 8; bytes.size() - pos >= 4;) {
            const auto key = U32(bytes, pos);
            if (key == 0x075bcd15) {
                return m_chunks.contains(kStory) &&
                       std::ranges::all_of(bytes.subspan(pos + 4), [](uint8_t byte) { return byte == 0; });
            }
            if (bytes.size() - pos < 12) return false;
            const auto size = U32(bytes, pos + 4);
            if (size > bytes.size() - pos - 12 || U32(bytes, pos + 8 + size) != key ||
                !m_chunks.emplace(key, bytes.subspan(pos + 8, size)).second) {
                return false;
            }
            pos += 12 + size;
        }
        return false;
    }

    Bytes Chunk(uint32_t type) const {
        const auto it = m_chunks.find(type);
        return it == m_chunks.end() ? Bytes{} : it->second;
    }

    // Cada registro tem a chave do item, a chave do atributo e dois valores de 64 bits.
    Keys WithStatus(uint32_t chunk, std::optional<uint32_t> status = std::nullopt) const {
        Keys keys;
        const auto bytes = Chunk(chunk);
        constexpr size_t kRecordSize = 24;
        if (bytes.size() % kRecordSize != 0) return keys;
        for (size_t pos = 0; pos < bytes.size(); pos += kRecordSize) {
            if (U32(bytes, pos + 4) == kDefault && U32(bytes, pos + 12) == 0 &&
                (!status || U32(bytes, pos + 8) == *status)) {
                keys.insert(U32(bytes, pos));
            }
        }
        return keys;
    }

private:
    std::vector<uint8_t> m_bytes;
    std::unordered_map<uint32_t, Bytes> m_chunks;
};

// Chaves dos capítulos na ordem dos troféus da campanha e dos packs.
constexpr std::array<uint32_t, 14> kCampaign = {
    0x25c45550, 0x54b5d86d, 0x4abed0eb, 0x3a11dbe9, 0xde2bbd3d, 0x2854fb20, 0xa73a997f,
    0xe474a0d7, 0x9e142e44, 0x53ead258, 0xb05630f5, 0x8e5ba557, 0x8e2aa91e, 0xb597344c,
};

struct LevelPack {
    int dlc;
    int trophy;
    uint32_t chapter;
};

constexpr LevelPack kLevelPacks[] = {
    {1, 39, 0x118bd916},  // Simpsons
    {2, 42, 0x5c8b8386},  // Back to the Future
    {3, 45, 0x1918b9d4},  // Portal
    {5, 48, 0xbd55b1b7},  // Doctor Who
    {6, 51, 0xfd8bb98f},  // Ghostbusters
    {7, 54, 0xb1e66aa3},  // Midway Arcade
    {10, 57, 0x6360c61d}, // Adventure Time
    {14, 63, 0x763e1863}, // Mission: Impossible
    {20, 69, 0x0288b7fa}, // Sonic
    {26, 75, 0x17e22010}, // The Goonies
};

struct StoryPack {
    int dlc;
    int trophy;
    std::array<uint32_t, 6> chapters;
};

constexpr StoryPack kStoryPacks[] = {
    {12, 60, {0x77db60dc, 0xab51b347, 0x57d331a6, 0x98b1b859, 0xcd0475d8, 0x2a5e2420}}, // Ghostbusters (2016)
    {18, 66, {0x3784dda6, 0x35b4272d, 0x1b7fda1f, 0x4b0d6c7f, 0xed54eb5f, 0xc1838394}}, // Fantastic Beasts
    {23, 72, {0xf6d805b2, 0x0495ce65, 0x16b0f0b5, 0xdfe00428, 0x462cdcce, 0x2d5b4ceb}}, // The LEGO Batman Movie
};

constexpr std::string_view kWorlds[] = {
    "BTTF", "Simpsons", "ApertureScience", "DoctorWho", "Ghostbusters", "RetroGame", "DC", "LegoMovie",
    "Ninjago", "Chima", "LOTR", "Jurassic", "ScoobyDoo", "Oz", "Ghostbusters2016", "AdventureTime",
    "MissionImpossible", "FantasticBeasts", "Sonic", "LEGOBatman", "Goonies", "TeenTitans",
    "PowerpuffGirls", "Beetlejuice", "HarryPotter", "ATeam", "Gremlins", "ET", "KnightRider", "LEGOCity",
};

constexpr uint32_t WorldVisitedKey(std::string_view world) {
    return SaveKey("_Visited", SaveKey(world, SaveKey("HUBW_")));
}

int BatmobileModel(const SaveFile& save) {
    // Cabeçalho de 8 bytes, 256 registros de 80 bytes e rodapé de 32 bytes.
    // O byte após a chave do veículo identifica o modelo (0, 1 ou 2).
    const auto bytes = save.Chunk(SaveKey("UpgradeTreesManager"));
    if (bytes.size() != 0x5028) return 0;
    for (size_t pos = 8; pos < bytes.size() - 32; pos += 80) {
        if (U32(bytes, pos) == SaveKey("Batmobile") && bytes[pos + 4] <= 2) return bytes[pos + 4];
    }
    return 0;
}

struct Progress {
    std::bitset<128> trophies;
    Keys gold_bricks, minikits, races, quests, renovations, visits;
    uint32_t race_count = 0;

    void AddCollectables(const SaveFile& save) {
        gold_bricks.merge(save.WithStatus(kGoldBricks, kCollected));
        minikits.merge(save.WithStatus(kMinikits, kCollected));
        races.merge(save.WithStatus(kRaces, kComplete));
        quests.merge(save.WithStatus(kQuest, kComplete));
        renovations.merge(save.WithStatus(kRenovation, kCollected));
        visits.merge(save.WithStatus(kCheckpoints, kBeenTo));
    }

    void AddCampaign(const SaveFile& save) {
        const auto complete = save.WithStatus(kStory, kComplete);
        for (size_t i = 0; i < kCampaign.size(); ++i) trophies.set(i + 1, complete.contains(kCampaign[i]));
        trophies.set(16, std::ranges::all_of(kCampaign, [&](uint32_t key) { return complete.contains(key); }));
        // O jogo concede as cinco Pedras Fundamentais com a conclusão do quinto capítulo.
        trophies.set(17, trophies[5]);
        const auto checkpoints = save.WithStatus(kCheckpoints, kComplete);
        trophies.set(15, checkpoints.contains(SaveKey("Prologue")) && checkpoints.contains(SaveKey("IntroPuzzle")));
        const auto batmobile_model = BatmobileModel(save);
        trophies.set(19, batmobile_model >= 1);
        trophies.set(20, batmobile_model >= 2);

        // Achievements_Main serializa seis contadores cumulativos usados pelo motor.
        const auto counters = save.Chunk(SaveKey("Achievements_Main"));
        if (counters.size() == 24) {
            race_count = U32(counters, 0);
            trophies.set(30, U32(counters, 4) >= 20);
            trophies.set(33, U32(counters, 8) >= 25);
            trophies.set(34, U32(counters, 12) >= 25);
            trophies.set(35, U32(counters, 16) >= 25);
            trophies.set(36, U32(counters, 20) >= 50);
        }
    }

    void AddDlc(const SaveFile& save, int dlc) {
        for (const auto& pack : kLevelPacks) {
            if (pack.dlc != dlc) continue;
            if (!save.WithStatus(kStory).contains(pack.chapter)) return;
            trophies.set(pack.trophy, save.WithStatus(kStory, kComplete).contains(pack.chapter));
            trophies.set(pack.trophy + 1, !save.WithStatus(kMinikits, kCollected).empty());
            trophies.set(pack.trophy + 2, !save.WithStatus(kTrueHero, kCollected).empty());
            return;
        }
        for (const auto& pack : kStoryPacks) {
            if (pack.dlc != dlc) continue;
            const auto chapters = save.WithStatus(kStory);
            if (!std::ranges::all_of(pack.chapters, [&](uint32_t key) { return chapters.contains(key); })) return;
            const auto complete = save.WithStatus(kStory, kComplete);
            trophies.set(pack.trophy, std::ranges::all_of(pack.chapters, [&](uint32_t key) { return complete.contains(key); }));
            trophies.set(pack.trophy + 1, !save.WithStatus(kQuest, kComplete).empty());
            trophies.set(pack.trophy + 2, !save.WithStatus(kTrueHero, kCollected).empty());
            return;
        }
    }

    void Finish() {
        trophies.set(18, minikits.size() >= 30);
        trophies.set(21, std::ranges::any_of(kWorlds, [&](auto world) { return visits.contains(WorldVisitedKey(world)); }));
        trophies.set(22, visits.contains(WorldVisitedKey("DC")) && visits.contains(WorldVisitedKey("LOTR")) &&
                             visits.contains(WorldVisitedKey("LegoMovie")));
        trophies.set(23, gold_bricks.size() >= 5);
        trophies.set(24, gold_bricks.size() >= 30);
        trophies.set(25, race_count != 0 || !races.empty());
        trophies.set(26, race_count >= 5 || races.size() >= 5);
        trophies.set(27, !quests.empty());
        trophies.set(28, !renovations.empty());
        trophies.set(29, renovations.size() >= 15);
    }
};

} // namespace

std::optional<std::bitset<128>> ReadSaveTrophies(const std::filesystem::path& main_file) {
    SaveFile main;
    if (!main.Read(main_file, false)) return std::nullopt;

    Progress progress;
    progress.AddCampaign(main);
    progress.AddCollectables(main);
    for (int dlc = 1; dlc <= 31; ++dlc) {
        if (dlc == 15) continue;
        char filename[] = "DLC00";
        filename[3] = static_cast<char>('0' + dlc / 10);
        filename[4] = static_cast<char>('0' + dlc % 10);
        SaveFile save;
        if (save.Read(main_file.parent_path() / filename, true)) {
            progress.AddCollectables(save);
            progress.AddDlc(save, dlc);
        }
    }
    progress.Finish();
    return progress.trophies;
}

} // namespace hle::trophy
