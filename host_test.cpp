#include <cassert>
#include <filesystem>
#include <fstream>
#include <io.h>
#include <direct.h>
void OSReport(const char*, ...) {}
int mkdir(const char* path, int) { return _mkdir(path); }
int fsync(int fd) { return _commit(fd); }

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


namespace {
constexpr unsigned long long kGame = 0x00050000101c9500ULL;
constexpr unsigned kProfile = 0x80000001;
constexpr bool kSaveOnUsb = false;
constexpr char kMount[] = "saveguard";
constexpr char kSd[] = "host-test/backups";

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


int main() {
    namespace fs = std::filesystem;
    fs::create_directories("host-test/live/nested");
    fs::create_directories(kSd);
    const std::string destination = std::string(kSd) + "/profile";
    const std::string source = "host-test/live";
    auto count = [&]() {
        return std::distance(fs::directory_iterator(destination), fs::directory_iterator());
    };
    for (char revision = 'A'; revision <= 'D'; ++revision) {
        std::ofstream(source + "/nested/save", std::ios::binary).put(revision);
        assert(Snapshot(source, destination));
        assert(count() == std::min(revision - 'A' + 1, 3));
    }
    fs::create_directory(destination + "/.pending");
    std::ofstream(destination + "/.pending/stale", std::ios::binary).put('X');
    assert(Snapshot(source, destination));
    assert(count() == 3 && !fs::exists(destination + "/.pending"));
    for (const auto& entry : fs::directory_iterator(destination)) {
        auto filename = entry.path().filename().string();
        assert(filename.substr(0, 10) != "0000000001");
        if (filename.substr(0, 10) == "0000000004") {
            assert(std::ifstream(entry.path() / "nested/save", std::ios::binary).get() == 'D');
        }
    }
    fs::rename(source + "/nested/save", source + "/other");
    assert(Snapshot(source, destination));
    assert(count() == 3);
    return 0;
}
