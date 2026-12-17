#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::atomic<bool> g_running{true};
std::thread g_worker;

fs::path GetKnownDir(REFKNOWNFOLDERID folder_id) {
    PWSTR raw_path = nullptr;
    if (FAILED(SHGetKnownFolderPath(folder_id, KF_FLAG_DEFAULT, nullptr, &raw_path)) || !raw_path) {
        return {};
    }
    fs::path result(raw_path);
    CoTaskMemFree(raw_path);
    return result;
}

bool HasAllowedPrefix(const std::wstring& filename) {
    return filename.rfind(L"GA811", 0) == 0 || filename.rfind(L"GA812", 0) == 0;
}

fs::path BuildGalleryOutputPath(const fs::path& src_file, const fs::path& out_dir) {
    return out_dir / (src_file.stem().wstring() + L".jpg");
}

bool WaitUntilFileStable(const fs::path& file_path) {
    std::uintmax_t prev_size = static_cast<std::uintmax_t>(-1);
    int stable_checks = 0;

    for (int i = 0; i < 20 && g_running.load(); ++i) {
        std::error_code ec;
        if (!fs::exists(file_path, ec) || !fs::is_regular_file(file_path, ec)) {
            return false;
        }
        const auto size = fs::file_size(file_path, ec);
        if (!ec && size > 0 && size == prev_size) {
            if (++stable_checks >= 2) {
                return true;
            }
        } else {
            stable_checks = 0;
            prev_size = size;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return prev_size > 0 && prev_size != static_cast<std::uintmax_t>(-1);
}

void ExtractJpegFromFile(const fs::path& src_file, const fs::path& out_file) {
    std::ifstream in(src_file, std::ios::binary);
    if (!in) {
        return;
    }

    std::vector<std::uint8_t> buf((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
    if (buf.size() < 4) {
        return;
    }

    // Search for JPEG Start Of Image (FF D8 FF)
    size_t soi = static_cast<size_t>(-1);
    for (size_t i = 0; i + 2 < buf.size(); ++i) {
        if (buf[i] == 0xFF && buf[i + 1] == 0xD8 && buf[i + 2] == 0xFF) {
            soi = i;
            break;
        }
    }
    if (soi == static_cast<size_t>(-1)) {
        return;
    }

    // Search for last JPEG End Of Image (FF D9) after SOI
    size_t end_pos = buf.size();
    for (size_t i = buf.size(); i > soi + 2; --i) {
        if (buf[i - 2] == 0xFF && buf[i - 1] == 0xD9) {
            end_pos = i;
            break;
        }
    }

    std::error_code ec;
    fs::create_directories(out_file.parent_path(), ec);

    std::ofstream out(out_file, std::ios::binary | std::ios::trunc);
    if (out) {
        out.write(reinterpret_cast<const char*>(buf.data() + soi),
                  static_cast<std::streamsize>(end_pos - soi));
    }
}

void CollectStorageDirs(const fs::path& roaming_dir, std::vector<fs::path>& out_dirs) {
    out_dirs.clear();
    std::error_code ec;
    if (!fs::exists(roaming_dir, ec) || !fs::is_directory(roaming_dir, ec)) {
        return;
    }

    const fs::path rel_tail = fs::path(L"data") / L"7952987A" / L"storage";

    for (const auto& runner_entry : fs::directory_iterator(roaming_dir, ec)) {
        if (!g_running.load()) {
            return;
        }
        if (!runner_entry.is_directory(ec)) {
            continue;
        }

        // Pattern 1: %APPDATA%\<Runner>\data\7952987A\storage
        const fs::path direct_storage = runner_entry.path() / rel_tail;
        if (fs::exists(direct_storage, ec) && fs::is_directory(direct_storage, ec)) {
            out_dirs.push_back(direct_storage);
        }

        // Pattern 2 (nested profile/container): %APPDATA%\<Runner>\<Sub>\data\7952987A\storage
        for (const auto& sub_entry : fs::directory_iterator(runner_entry.path(), ec)) {
            if (!g_running.load()) {
                return;
            }
            if (!sub_entry.is_directory(ec)) {
                continue;
            }
            const fs::path nested_storage = sub_entry.path() / rel_tail;
            if (fs::exists(nested_storage, ec) && fs::is_directory(nested_storage, ec)) {
                out_dirs.push_back(nested_storage);
            }
        }
    }
}

void SyncExistingFiles(
    const std::vector<fs::path>& storage_dirs,
    const fs::path& output_dir,
    std::unordered_map<std::wstring, std::unordered_set<std::wstring>>& seen_by_dir) {
    for (const auto& dir : storage_dirs) {
        if (!g_running.load()) {
            return;
        }

        auto& seen_set = seen_by_dir[dir.wstring()];
        std::error_code ec;

        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (!g_running.load()) {
                return;
            }
            if (!entry.is_regular_file(ec)) {
                continue;
            }

            const std::wstring name = entry.path().filename().wstring();
            seen_set.insert(name);

            if (!HasAllowedPrefix(name)) {
                continue;
            }

            const fs::path out_file = BuildGalleryOutputPath(entry.path(), output_dir);
            if (!fs::exists(out_file, ec)) {
                ExtractJpegFromFile(entry.path(), out_file);
            }
        }
    }
}

void WatchLoop() {
    const fs::path roaming = GetKnownDir(FOLDERID_RoamingAppData);
    const fs::path pictures = GetKnownDir(FOLDERID_Pictures);
    if (roaming.empty() || pictures.empty()) {
        return;
    }

    const fs::path output_dir = pictures / L"GTA 6 Gallery";

    // Map: storage directory key -> set of already-seen filenames in that directory
    std::unordered_map<std::wstring, std::unordered_set<std::wstring>> seen_by_dir;
    std::vector<fs::path> storage_dirs;

    // On startup, check existing GA811/GA812 files against the gallery folder and create missing ones
    CollectStorageDirs(roaming, storage_dirs);
    SyncExistingFiles(storage_dirs, output_dir, seen_by_dir);

    while (g_running.load()) {
        CollectStorageDirs(roaming, storage_dirs);

        for (const auto& dir : storage_dirs) {
            if (!g_running.load()) {
                break;
            }

            auto& seen_set = seen_by_dir[dir.wstring()];
            std::error_code ec;
            for (const auto& entry : fs::directory_iterator(dir, ec)) {
                if (!g_running.load()) {
                    break;
                }
                if (!entry.is_regular_file(ec)) {
                    continue;
                }

                const std::wstring name = entry.path().filename().wstring();
                if (seen_set.find(name) != seen_set.end()) {
                    continue;
                }
                seen_set.insert(name);

                if (!HasAllowedPrefix(name)) {
                    continue;
                }

                const fs::path out_file = BuildGalleryOutputPath(entry.path(), output_dir);
                if (!fs::exists(out_file, ec) && WaitUntilFileStable(entry.path())) {
                    ExtractJpegFromFile(entry.path(), out_file);
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
}

} // namespace

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID) {
    switch (ul_reason_for_call) {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        g_running.store(true);
        g_worker = std::thread(WatchLoop);
        break;
    case DLL_PROCESS_DETACH:
        g_running.store(false);
        if (g_worker.joinable()) {
            g_worker.join();
        }
        break;
    default:
        break;
    }
    return TRUE;
}