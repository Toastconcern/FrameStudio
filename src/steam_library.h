#pragma once

#include "home_platform.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

namespace steamlibrary {

struct App {
    uint32_t id = 0;
    std::string name;
};

inline bool vdfToken(std::istream& file, std::string& value) {
    value.clear();
    for (char ch; file >> ch;) {
        if (ch == '{' || ch == '}') { value = ch; return true; }
        if (ch == '/' && file.peek() == '/') {
            std::string comment;
            std::getline(file, comment);
            continue;
        }
        if (ch != '"') return false;
        while (file.get(ch)) {
            if (ch == '"') return true;
            if (ch == '\\' && (file.peek() == '\\' || file.peek() == '"')) file.get(ch);
            value += ch;
        }
        return false;
    }
    return false;
}

inline uint32_t number(const std::string& text) {
    uint32_t value = 0;
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end ? value : 0;
}

inline App readManifest(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::string key, value, installDir;
    App app;
    uint32_t flags = 0;
    if (!vdfToken(in, key) || key != "AppState" || !vdfToken(in, value) || value != "{") return {};
    int depth = 1;
    while (depth && vdfToken(in, key)) {
        if (key == "}") { --depth; continue; }
        if (!vdfToken(in, value)) return {};
        if (value == "{") { ++depth; continue; }
        if (depth != 1) continue;
        if (key == "appid") app.id = number(value);
        else if (key == "name") app.name = value;
        else if (key == "StateFlags") flags = number(value);
        else if (key == "installdir") installDir = value;
    }
    if (depth != 0 || !(flags & 4) || app.name.empty() || installDir.rfind("SteamLinuxRuntime", 0) == 0 ||
        installDir.rfind("Proton ", 0) == 0 || installDir == "Steamworks Shared") return {};
    return app;
}

inline std::vector<App> installed() {
    std::vector<App> apps;
#ifdef __linux__
    namespace fs = std::filesystem;
    const char* home = std::getenv("HOME");
    if (!home || !*home) return apps;
    const fs::path root = fs::path(home) / ".local/share/Steam";
    std::set<fs::path> libraries{root};
    std::ifstream folders(root / "steamapps/libraryfolders.vdf");
    std::string token, path;
    while (vdfToken(folders, token)) {
        if (token == "path" && vdfToken(folders, path) && fs::path(path).is_absolute()) libraries.insert(fs::path(path));
    }
    std::set<uint32_t> seen;
    for (const auto& library : libraries) {
        std::error_code ec;
        fs::directory_iterator it(library / "steamapps", ec), end;
        for (; it != end && !ec; it.increment(ec)) {
            const auto name = it->path().filename().string();
            if (name.rfind("appmanifest_", 0) != 0 || it->path().extension() != ".acf" || !it->is_regular_file(ec)) continue;
            App app = readManifest(it->path());
            if (app.id && seen.insert(app.id).second) apps.push_back(std::move(app));
        }
    }
    std::error_code ec;
    if (fs::exists("/var/lib/flatpak/app/com.brave.Browser", ec) ||
        fs::exists(fs::path(home) / ".local/share/flatpak/app/com.brave.Browser", ec))
        apps.push_back({0, "Brave"});
    std::sort(apps.begin(), apps.end(), [](const App& a, const App& b) { return a.name < b.name; });
#endif
    return apps;
}

inline bool launch(const App& app) {
#ifdef __linux__
    if (!app.id) return homeos::run({"/usr/bin/flatpak", "run", "com.brave.Browser"}, 0, false) == 0;
    return homeos::run({"/usr/bin/steam", "steam://rungameid/" + std::to_string(app.id)}, 0, false) == 0;
#else
    return false;
#endif
}
} // namespace steamlibrary
