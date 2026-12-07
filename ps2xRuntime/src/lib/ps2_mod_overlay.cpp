// buzz-native: file overlay of the disc (PS2X_MOD_DIR), see runtime/ps2_mod_overlay.h
#include "runtime/ps2_mod_overlay.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace
{
    std::string lower(std::string s)
    {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    // Component by component, exact name first, then case-insensitive; a regular file at the end
    bool findFile(const std::filesystem::path &root, const std::filesystem::path &relative, std::filesystem::path &out)
    {
        std::error_code ec;
        std::filesystem::path current = root;
        for (const auto &component : relative)
        {
            const std::string name = component.string();
            if (name.empty() || name == "." || name == "/")
                continue;
            if (name == "..")
                return false;
            const std::filesystem::path direct = current / component;
            if (std::filesystem::exists(direct, ec) && !ec)
            {
                current = direct;
                continue;
            }
            const std::string needle = lower(name);
            bool matched = false;
            for (const auto &entry : std::filesystem::directory_iterator(current, ec))
            {
                if (lower(entry.path().filename().string()) == needle)
                {
                    current = entry.path();
                    matched = true;
                    break;
                }
            }
            if (!matched)
                return false;
        }
        if (!std::filesystem::is_regular_file(current, ec) || ec)
            return false;
        out = current;
        return true;
    }

    std::vector<std::filesystem::path> overlayDirs(const std::filesystem::path &cdRoot)
    {
        std::vector<std::filesystem::path> dirs;
        const char *env = std::getenv("PS2X_MOD_DIR");
        if (!env || !env[0] || (env[0] == '0' && !env[1]))
            return dirs;
        std::string list(env);
        size_t start = 0;
        while (start <= list.size())
        {
            size_t end = list.find_first_of(":;", start);
            if (end == std::string::npos)
                end = list.size();
            const std::string item = list.substr(start, end - start);
            start = end + 1;
            if (item.empty())
                continue;
            std::filesystem::path dir(item);
            if (dir.is_relative())
                dir = cdRoot / dir;
            std::error_code ec;
            if (std::filesystem::is_directory(dir, ec) && !ec)
            {
                dirs.push_back(dir.lexically_normal());
                std::cerr << "[mod] overlay " << dirs.back().string() << std::endl;
            }
            else
            {
                std::cerr << "[mod] overlay " << dir.string() << " missing, ignored" << std::endl;
            }
        }
        return dirs;
    }
}

namespace ps2x
{
    bool modOverlayResolve(const std::filesystem::path &cdRoot, const std::filesystem::path &relative,
                           std::filesystem::path &out)
    {
        static std::mutex mutex;
        static bool loaded = false;
        static std::filesystem::path loadedRoot;
        static std::vector<std::filesystem::path> dirs;
        static std::set<std::string> logged;
        std::lock_guard<std::mutex> lock(mutex);
        if (!loaded || loadedRoot != cdRoot)
        {
            dirs = overlayDirs(cdRoot);
            loadedRoot = cdRoot;
            loaded = true;
        }
        if (dirs.empty())
            return false;
        std::string rel = relative.generic_string();
        std::replace(rel.begin(), rel.end(), '\\', '/');
        while (!rel.empty() && rel.front() == '/')
            rel.erase(rel.begin());
        if (const size_t semi = rel.find(';'); semi != std::string::npos) // ISO 9660 version suffix
            rel.erase(semi);
        if (rel.empty())
            return false;
        for (const auto &dir : dirs)
        {
            if (findFile(dir, std::filesystem::path(rel), out))
            {
                if (logged.insert(lower(rel)).second)
                    std::cerr << "[mod] " << rel << " <- " << out.string() << std::endl;
                return true;
            }
        }
        return false;
    }
}
