#pragma once

#include <bitset>
#include <filesystem>
#include <optional>

namespace hle::trophy {

// Lê o progresso do slot escolhido e das DLCs gravadas no mesmo slot.
std::optional<std::bitset<128>> ReadSaveTrophies(const std::filesystem::path& main_file);

} // namespace hle::trophy
