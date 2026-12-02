#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <filesystem>
#include <set>
#include "trophy_defs.h"

namespace hle::trophy {

struct ToastState {
    int trophy_id = -1;
    char type = 'B';
    std::string title;
    std::string desc;
    std::string popup_style = "ps5"; // trophy_popup::kStyleKeys (3.0: ps5, ps4, ps3, xbox, xbox360, wiiu, steam, switch)
    float time_remaining = 0.0f;
    float total_duration = 5.5f;
    bool active = false;
};

class TrophyManager {
public:
    static TrophyManager& Instance();

    void Init(const std::filesystem::path& root_path, const std::filesystem::path& saves_dir);

    // Called from sceNpTrophyUnlockTrophy
    bool UnlockTrophy(int trophy_id, int* platinum_id);

    // Called from sceNpTrophyGetTrophyUnlockState
    void GetUnlockState(uint32_t* flags, uint32_t* count);

    bool IsUnlocked(int trophy_id) const;
    uint64_t GetTimestamp(int trophy_id) const;
    void GetProgress(int* unlocked, int* total, int* plat, int* gold, int* silver, int* bronze) const;

    void SetSoundType(const std::string& sound_name);
    std::string GetSoundType() const;
    void CycleSoundType();
    void PlayPreviewSound();
    void PlayTrophySound(char type = 'G');

    void SetPopupStyle(const std::string& style);
    std::string GetPopupStyle() const;
    void CyclePopupStyle();

    void ResetTrophies();

    void CheckRetroactiveSave(const std::filesystem::path& main_file);

    // Toast notifications
    void Update(float delta_sec);
    bool HasActiveToast() const;
    ToastState GetActiveToast() const;

    const TrophyDef* FindDef(int trophy_id) const;
    const std::filesystem::path& GetRootPath() const { return m_root_path; }

private:
    TrophyManager();
    ~TrophyManager() = default;

    void LoadTrophyXml();
    void SaveTrophyXml();
    bool RecordUnlock(int trophy_id, int* platinum_id);

    mutable std::recursive_mutex m_mutex;
    std::filesystem::path m_root_path;
    std::filesystem::path m_saves_dir;
    std::filesystem::path m_xml_path;

    uint32_t m_flags[4] = {}; // 128-bit bitmask
    uint64_t m_timestamps[128] = {};
    std::string m_sound_type = "auto"; // 3.0: auto (o som do console do pop-up), playstation, xbox, steam, off
    std::string m_popup_style = "ps5";  // trophy_popup::kStyleKeys

    std::deque<int> m_toast_queue;
    ToastState m_active_toast;
    float m_toast_cooldown = 0.0f;
    bool m_initialized = false;
    bool m_retroactive_disabled = false;
    std::set<std::filesystem::path> m_checked_saves;
};

} // namespace hle::trophy
