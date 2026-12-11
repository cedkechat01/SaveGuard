#include <coreinit/debug.h>
#include <coreinit/title.h>
#include <mocha/mocha.h>
#include <wups.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

WUPS_PLUGIN_NAME("SaveGuard");
WUPS_PLUGIN_DESCRIPTION("Keeps three versions of one Wii U save on SD");
WUPS_PLUGIN_VERSION("v0.1.0");
WUPS_PLUGIN_AUTHOR("SaveGuard contributors");
WUPS_PLUGIN_LICENSE("MIT");
WUPS_USE_WUT_DEVOPTAB();

namespace {
constexpr unsigned long long kGame = 0x00050000101c9500ULL;
constexpr unsigned kProfile = 0x80000001;
constexpr bool kSaveOnUsb = false;
constexpr char kMount[] = "saveguard";
constexpr char kSd[] = "fs:/vol/external01/wiiu/saveguard";

struct Entry {
    std::string path;
    bool directory;
    off_t size;
    bool operator==(const Entry&) const = default;
};

alignas(64) unsigned char readBuffer[16384];
alignas(64) unsigned char compareBuffer[16384];

bool List(const std::string& path, std::vector<std::string>& names) {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(path.c_str()), closedir);
    if (!dir) return false;

    for (;;) {
        errno = 0;
        const auto* entry = readdir(dir.get());
        // WUT and libmocha may report ENOENT at the end of a directory.
        if (!entry) return errno == 0 || errno == ENOENT;

        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (name.empty() || name.find_first_of("/\\:") != std::string::npos) {
            return false;
        }
        names.push_back(name);
    }
}

bool Scan(const std::string& root, const std::string& prefix,
          std::vector<Entry>& entries) {
    std::vector<std::string> names;
    if (!List(root + prefix, names)) return false;
    std::sort(names.begin(), names.end());

    for (const auto& name : names) {
        const auto relative = prefix + "/" + name;
        struct stat info {};
        if (stat((root + relative).c_str(), &info) != 0) return false;
        if (S_ISDIR(info.st_mode)) {
            entries.push_back({relative, true, 0});
            if (!Scan(root, relative, entries)) return false;
        } else {
            if (!S_ISREG(info.st_mode) || info.st_size < 0) return false;
            entries.push_back({relative, false, info.st_size});
        }
    }
    return true;
}

bool Transfer(const std::string& from, const std::string& to,
              off_t remaining, bool compare) {
    using File = std::unique_ptr<FILE, decltype(&fclose)>;
    File input(fopen(from.c_str(), "rb"), fclose);
    File other(fopen(to.c_str(), compare ? "rb" : "wb"), fclose);
    if (!input || !other) return false;

    while (remaining > 0) {
        const auto count = static_cast<size_t>(
            std::min<off_t>(remaining, sizeof(readBuffer)));
        if (fread(readBuffer, 1, count, input.get()) != count) return false;
        if (compare) {
            if (fread(compareBuffer, 1, count, other.get()) != count ||
                memcmp(readBuffer, compareBuffer, count) != 0) return false;
        } else if (fwrite(readBuffer, 1, count, other.get()) != count) {
            return false;
        }
        remaining -= static_cast<off_t>(count);
    }

    if (compare) return true;
    const bool flushed = fflush(other.get()) == 0 && fsync(fileno(other.get())) == 0;
    const bool closed = fclose(other.release()) == 0;
    return flushed && closed;
}

bool RemoveArchive(const std::string& root) {
    std::vector<Entry> entries;
    if (!Scan(root, "", entries)) return false;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        const auto path = root + it->path;
        if ((it->directory ? rmdir(path.c_str()) : unlink(path.c_str())) != 0) {
            return false;
        }
    }
    return rmdir(root.c_str()) == 0;
}

bool EnsureDirectory(const std::string& path) {
    if (mkdir(path.c_str(), 0777) == 0) return true;
    if (errno != EEXIST) return false;
    struct stat info {};
    return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool ArchiveName(const std::string& name) {
    return name.size() == 26 && name[10] == '_' && name[19] == '-' &&
           name.substr(0, 10).find_first_not_of("0123456789") == std::string::npos &&
           name.substr(11, 8).find_first_not_of("0123456789") == std::string::npos &&
           name.substr(20).find_first_not_of("0123456789") == std::string::npos;
}

bool Snapshot(const std::string& source, const std::string& destination) {
    std::vector<Entry> entries;
    if (!Scan(source, "", entries) || entries.empty()) return false;
    if (!EnsureDirectory(kSd) || !EnsureDirectory(destination)) return false;

    std::vector<std::string> archives;
    if (!List(destination, archives)) return false;
    std::erase_if(archives, [](const auto& name) { return !ArchiveName(name); });
    std::sort(archives.begin(), archives.end());

    const auto pending = destination + "/.pending";
    struct stat info {};
    if (stat(pending.c_str(), &info) == 0) {
        if (!S_ISDIR(info.st_mode) || !RemoveArchive(pending)) return false;
    } else if (errno != ENOENT) {
        return false;
    }

    bool unchanged = false;
    if (!archives.empty()) {
        const auto last = destination + "/" + archives.back();
        std::vector<Entry> previous;
        unchanged = Scan(last, "", previous) && entries == previous &&
                    std::all_of(entries.begin(), entries.end(), [&](const Entry& entry) {
                        return entry.directory || Transfer(source + entry.path,
                            last + entry.path, entry.size, true);
                    });
    }

    if (!unchanged) {
        if (mkdir(pending.c_str(), 0777) != 0) return false;
        for (const auto& entry : entries) {
            const auto target = pending + entry.path;
            const bool ok = entry.directory ? mkdir(target.c_str(), 0777) == 0
                : Transfer(source + entry.path, target, entry.size, false);
            if (!ok) return false;
        }

        const auto now = std::time(nullptr);
        const auto* calendar = std::localtime(&now);
        char date[16] = "00000000-000000";
        if (calendar && !std::strftime(date, sizeof(date), "%Y%m%d-%H%M%S", calendar)) {
            std::strcpy(date, "00000000-000000");
        }

        const auto sequence = archives.empty() ? 1ULL
            : std::strtoull(archives.back().c_str(), nullptr, 10) + 1;
        if (sequence > 9999999999ULL) return false;

        char name[27];
        std::snprintf(name, sizeof(name), "%010llu_%s", sequence, date);
        const auto finalPath = destination + "/" + name;
        if (rename(pending.c_str(), finalPath.c_str()) != 0) return false;
        archives.emplace_back(name);
        OSReport("[SaveGuard] Saved %s\n", name);
    }

    for (size_t i = 0; i + 3 < archives.size(); ++i) {
        if (!RemoveArchive(destination + "/" + archives[i])) return false;
    }
    return true;
}
}

ON_APPLICATION_START() {
    const auto title = OSGetTitleID();
    if (title != 0x0005001010040000ULL &&
        title != 0x0005001010040100ULL &&
        title != 0x0005001010040200ULL) return;

    if (Mocha_InitLibrary() != MOCHA_RESULT_SUCCESS) {
        OSReport("[SaveGuard] Mocha init failed\n");
        return;
    }

    const char* volume = kSaveOnUsb ? "/vol/storage_usb01" : "/vol/storage_mlc01";
    if (Mocha_MountFS(kMount, nullptr, volume) == MOCHA_RESULT_SUCCESS) {
        char source[80];
        char folder[32];
        std::snprintf(source, sizeof(source), "%s:/usr/save/%08x/%08x/user/%08x",
                      kMount, static_cast<unsigned>(kGame >> 32),
                      static_cast<unsigned>(kGame), kProfile);
        std::snprintf(folder, sizeof(folder), "%016llx_%08x", kGame, kProfile);

        if (!Snapshot(source, std::string(kSd) + "/" + folder)) {
            OSReport("[SaveGuard] Save missing or backup failed\n");
        }
        Mocha_UnmountFS(kMount);
    } else {
        OSReport("[SaveGuard] Save volume unavailable\n");
    }
    Mocha_DeInitLibrary();
}
