#include "hle/trophy_save.h"

#include <chrono>
#include <cstdint>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {

using Bytes = std::vector<uint8_t>;

void Check(bool ok, const char* what) {
    if (!ok) throw std::runtime_error(what);
}

void Add(Bytes& out, uint32_t word) {
    for (int shift = 0; shift < 32; shift += 8) out.push_back(static_cast<uint8_t>(word >> shift));
}

uint32_t Hash(const Bytes& bytes) {
    uint32_t hash = 0xffffffff;
    for (const uint8_t byte : bytes) hash = (hash * 0x01000193) ^ byte;
    return ~hash;
}

Bytes Words(std::initializer_list<uint32_t> words) {
    Bytes out;
    for (const auto word : words) Add(out, word);
    return out;
}

Bytes Entry(uint32_t id, uint32_t state) {
    return Words({id, 0x3f1ccb38, state, 0, state, 0});
}

void Chunk(Bytes& out, uint32_t tag, const Bytes& data) {
    Add(out, tag);
    Add(out, static_cast<uint32_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
    Add(out, tag);
}

void Write(const std::filesystem::path& file, const Bytes& bytes) {
    std::ofstream out(file, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    Check(static_cast<bool>(out), "could not create a save fixture");
}

Bytes Save(bool dlc, std::initializer_list<std::pair<uint32_t, Bytes>> chunks) {
    Bytes payload(dlc ? 8 : 0x440);
    Add(payload, 0x4dee7e53);
    Add(payload, dlc ? 21 : 28);
    for (const auto& [tag, data] : chunks) Chunk(payload, tag, data);
    Add(payload, 0x075bcd15);
    payload.resize(dlc ? 234817 : 308053);
    Bytes out = Words({13, Hash(Words({13})), 0, 0x502c3f10, Hash(payload), static_cast<uint32_t>(payload.size())});
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

} // namespace

int main() {
    const auto temp = std::filesystem::temp_directory_path() / ("ld-trophy-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    try {
        std::filesystem::create_directory(temp);
        const auto main = temp / "V2GAME01";
        constexpr uint32_t story = 0x60ad7021, complete = 0x76340124, locked = 0x726de363;
        const auto fresh = Save(false, {{story, Entry(0x25c45550, locked)}});
        Write(main, fresh);
        const auto locked_progress = hle::trophy::ReadSaveTrophies(main);
        Check(locked_progress && locked_progress->none(), "an unopened chapter must not earn a trophy");
        Write(temp / "DLC20", Save(true, {
            {story, Entry(0x0288b7fa, complete)},
            {0x331b6c77, Entry(123, 0xd8d82e0e)},
        }));
        auto imported = Save(false, {
            {story, Entry(0x25c45550, complete)},
            {0x5081eb33, Words({5, 20, 24, 25, 24, 50})},
        });
        Write(main, imported);
        const auto imported_progress = hle::trophy::ReadSaveTrophies(main);
        Check(imported_progress && imported_progress->count() == 8, "unexpected number of proven trophies");
        for (const int id : {1, 25, 26, 30, 34, 36, 69, 70}) {
            Check(imported_progress->test(id), "proven campaign, counter or DLC trophy missing");
        }
        imported.back() ^= 1;
        Write(main, imported);
        Check(!hle::trophy::ReadSaveTrophies(main), "a damaged save must not grant trophies");
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::filesystem::remove(temp / "V2GAME01");
    std::filesystem::remove(temp / "DLC20");
    std::filesystem::remove(temp);
}
