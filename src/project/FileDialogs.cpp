#include "project/FileDialogs.hpp"

#include <cstdlib>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <system_error>

#if defined(_WIN32) || defined(HEM_WINDOWS)
#  define HEM_FILE_DIALOGS_WIN32 1
#else
#  define HEM_FILE_DIALOGS_WIN32 0
#endif

#if HEM_FILE_DIALOGS_WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <shobjidl.h>
#  include <string>
#endif

namespace hem::project {

namespace {

namespace fs = std::filesystem;

// Newest regular file in `dir` whose extension matches `ext` (".hemproj").
std::optional<std::string> newestWithExt(const std::string& dir, const char* ext) {
    std::error_code ec;
    fs::path pick;
    fs::file_time_type best{};
    for (auto& de : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!de.is_regular_file(ec)) continue;
        if (de.path().extension() != ext) continue;
        const auto t = fs::last_write_time(de.path(), ec);
        if (ec) continue;
        if (pick.empty() || t > best) { pick = de.path(); best = t; }
    }
    if (pick.empty()) return std::nullopt;
    return pick.string();
}

// Every regular .wav / .mp3 / .flac / .mid file in `dir`, sorted for a stable order.
std::vector<std::string> mediaIn(const std::string& dir) {
    std::error_code ec;
    std::vector<std::string> out;
    for (auto& de : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        if (!de.is_regular_file(ec)) continue;
        std::string e = de.path().extension().string();
        for (auto& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (e == ".wav" || e == ".mp3" || e == ".flac" || e == ".mid" || e == ".midi")
            out.push_back(de.path().string());
    }
    std::sort(out.begin(), out.end());
    return out;
}

#if HEM_FILE_DIALOGS_WIN32
// RAII for a per-call COM apartment.
struct ComScope {
    bool ok = false;
    ComScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        ok = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
    }
    ~ComScope() { if (ok) CoUninitialize(); }
};

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w) {
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::optional<std::string> shellItemPath(IShellItem* item) {
    if (!item) return std::nullopt;
    PWSTR raw = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw)
        return std::nullopt;
    std::string path = narrow(raw);
    CoTaskMemFree(raw);
    if (path.empty()) return std::nullopt;
    return path;
}
#endif // HEM_FILE_DIALOGS_WIN32

} // namespace

#if HEM_FILE_DIALOGS_WIN32
// HEM_HEADLESS=1 means nobody is at the keyboard (GitHub's test machines,
// automated runs): never open a window that waits for a click, use the
// fallback choice instead. Unset or anything else: real dialogs on Windows.
bool dialogsAllowed() {
    const char* v = std::getenv("HEM_HEADLESS");
    return !(v && v[0] == '1');
}
#endif

std::optional<std::string> openHemProject(const std::string& fallbackDir) {
#if HEM_FILE_DIALOGS_WIN32
    ComScope com;
    if (dialogsAllowed() && com.ok) {
        IFileOpenDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&dlg))) && dlg) {
            const COMDLG_FILTERSPEC filters[] = {
                {L"HEM Project (*.hemproj)", L"*.hemproj"},
                {L"All files (*.*)", L"*.*"},
            };
            dlg->SetFileTypes(2, filters);
            dlg->SetTitle(L"Open HEM Project");
            std::optional<std::string> result;
            if (SUCCEEDED(dlg->Show(nullptr))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                    result = shellItemPath(item);
                    item->Release();
                }
            }
            dlg->Release();
            return result;   // nullopt on cancel
        }
    }
#endif
    return newestWithExt(fallbackDir, ".hemproj");
}

std::optional<std::string> saveHemProject(const std::string& fallbackDir,
                                          const std::string& suggestedName) {
#if HEM_FILE_DIALOGS_WIN32
    ComScope com;
    if (dialogsAllowed() && com.ok) {
        IFileSaveDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&dlg))) && dlg) {
            const COMDLG_FILTERSPEC filters[] = {
                {L"HEM Project (*.hemproj)", L"*.hemproj"},
            };
            dlg->SetFileTypes(1, filters);
            dlg->SetDefaultExtension(L"hemproj");
            dlg->SetTitle(L"Save HEM Project As");
            dlg->SetFileName(widen(suggestedName).c_str());
            std::optional<std::string> result;
            if (SUCCEEDED(dlg->Show(nullptr))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                    result = shellItemPath(item);
                    item->Release();
                }
            }
            dlg->Release();
            return result;   // nullopt on cancel
        }
    }
#endif
    return fallbackDir + "/" + suggestedName + ".hemproj";
}

std::vector<std::string> importMedia(const std::string& fallbackDir) {
#if HEM_FILE_DIALOGS_WIN32
    ComScope com;
    if (dialogsAllowed() && com.ok) {
        IFileOpenDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&dlg))) && dlg) {
            const COMDLG_FILTERSPEC filters[] = {
                {L"Audio / MIDI (*.wav;*.mp3;*.flac;*.mid)", L"*.wav;*.mp3;*.flac;*.mid;*.midi"},
                {L"All files (*.*)", L"*.*"},
            };
            dlg->SetFileTypes(2, filters);
            dlg->SetTitle(L"Import Songs / Stems / MIDI (WAV, MP3, FLAC, MID)");
            DWORD opts = 0;
            dlg->GetOptions(&opts);
            dlg->SetOptions(opts | FOS_ALLOWMULTISELECT);
            std::vector<std::string> result;
            if (SUCCEEDED(dlg->Show(nullptr))) {
                IShellItemArray* items = nullptr;
                if (SUCCEEDED(dlg->GetResults(&items)) && items) {
                    DWORD count = 0;
                    items->GetCount(&count);
                    for (DWORD i = 0; i < count; ++i) {
                        IShellItem* item = nullptr;
                        if (SUCCEEDED(items->GetItemAt(i, &item)) && item) {
                            if (auto p = shellItemPath(item)) result.push_back(*p);
                            item->Release();
                        }
                    }
                    items->Release();
                }
            }
            dlg->Release();
            return result;   // empty on cancel
        }
    }
#endif
    return mediaIn(fallbackDir);
}

std::optional<std::string> pickAudioFile(const std::string& title) {
#if HEM_FILE_DIALOGS_WIN32
    ComScope com;
    if (dialogsAllowed() && com.ok) {
        IFileOpenDialog* dlg = nullptr;
        if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(&dlg))) && dlg) {
            const COMDLG_FILTERSPEC filters[] = {
                {L"Audio (*.wav;*.mp3;*.flac)", L"*.wav;*.mp3;*.flac"},
                {L"All files (*.*)", L"*.*"},
            };
            dlg->SetFileTypes(2, filters);
            dlg->SetTitle(widen(title).c_str());
            std::optional<std::string> result;
            if (SUCCEEDED(dlg->Show(nullptr))) {
                IShellItem* item = nullptr;
                if (SUCCEEDED(dlg->GetResult(&item)) && item) {
                    result = shellItemPath(item);
                    item->Release();
                }
            }
            dlg->Release();
            return result;
        }
    }
#else
    (void)title;
#endif
    return std::nullopt;
}

} // namespace hem::project
