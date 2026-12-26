#pragma once

#include <filesystem>
#include <nlohmann/json.hpp>

bool BakeBistroScene(const std::filesystem::path& fbx, const std::filesystem::path& destination);
nlohmann::json LoadBistroScene(const std::filesystem::path& path);
