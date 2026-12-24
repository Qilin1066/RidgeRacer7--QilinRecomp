// A shortcut to the launcher on the player's desktop (shortcut.hpp).
#include "shortcut.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <iterator>
#include <system_error>

#include "kit_text.hpp"
#include "process.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

// COM for this thread while it lives (apartment-threaded, as the shell wants).
// A thread whose COM something else (SDL, a dialog) already started
// multithreaded says RPC_E_CHANGED_MODE: COM is there all the same, and only
// what this one started is ended.
struct Com {
    bool ok;
    bool started;
    Com() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        started = SUCCEEDED(hr);
        ok = started || hr == RPC_E_CHANGED_MODE;
    }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (started) CoUninitialize();
    }
};

template <typename T>
struct Ref {
    T* p = nullptr;
    Ref() = default;
    Ref(const Ref&) = delete;
    Ref& operator=(const Ref&) = delete;
    ~Ref() {
        if (p) p->Release();
    }
};

std::string hresult(HRESULT hr) { return system_message(static_cast<unsigned long>(hr)); }

// Where an existing shortcut points, and its arguments ("" if it can't be read).
struct Target {
    fs::path path;
    std::wstring arguments;
};
Target target_of(const fs::path& link) {
    const Com com;
    Ref<IShellLinkW> shell;
    Ref<IPersistFile> file;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&shell.p))) ||
        FAILED(shell.p->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file.p))) || FAILED(file.p->Load(link.c_str(), STGM_READ)))
        return {};
    wchar_t path[MAX_PATH * 4] = {};
    if (FAILED(shell.p->GetPath(path, static_cast<int>(std::size(path)), nullptr, SLGP_RAWPATH))) return {};
    wchar_t arguments[1024] = {};
    if (FAILED(shell.p->GetArguments(arguments, static_cast<int>(std::size(arguments))))) arguments[0] = L'\0';
    return {fs::path(path), arguments};
}

// A game of several is started by name (the launcher's --game); a download
// of one game needs none.
// Quoted: a game id may hold a space, and unquoted the launcher was started as `--game` its first word.
std::wstring arguments_for(const Kit& kit) { return kit.one_of_several() ? L"--game " + quote_argument(widen(kit.game)) : std::wstring(); }

}  // namespace

const char* shortcut_label() { return "Add a desktop shortcut"; }

fs::path desktop_shortcut(const Kit& kit) {
    PWSTR desktop = nullptr;
    fs::path out;
    // The title as a file name: "Name: Subtitle" can't be one as it is.
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop)) && desktop)
        out = fs::path(desktop) / widen(shortcut_file_name(kit.title, kit.game) + ".lnk");
    CoTaskMemFree(desktop);
    return out;
}

bool has_desktop_shortcut(const Kit& kit) {
    const fs::path link = desktop_shortcut(kit);
    std::error_code ec;
    if (link.empty() || !fs::is_regular_file(link, ec)) return false;
    const Target target = target_of(link);
    return !target.path.empty() && fs::equivalent(target.path, kit.launcher, ec) && target.arguments == arguments_for(kit);
}

std::expected<void, std::string> make_desktop_shortcut(const Kit& kit) {
    const fs::path link = desktop_shortcut(kit);
    if (link.empty()) return std::unexpected(std::string("Windows names no desktop folder"));
    const Com com;
    if (!com.ok) return std::unexpected(std::string("the shell can't be reached"));
    Ref<IShellLinkW> shell;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&shell.p));
    if (FAILED(hr)) return std::unexpected(hresult(hr));
    // Each part checked: a shortcut saved without its target or folder would start nothing.
    hr = shell.p->SetPath(kit.launcher.c_str());
    if (SUCCEEDED(hr) && kit.one_of_several()) hr = shell.p->SetArguments(arguments_for(kit).c_str());
    if (SUCCEEDED(hr)) hr = shell.p->SetWorkingDirectory(kit.top.c_str());
    if (SUCCEEDED(hr)) hr = shell.p->SetIconLocation(kit.launcher.c_str(), 0);
    if (SUCCEEDED(hr)) hr = shell.p->SetDescription(widen("Play " + kit.title).c_str());
    if (FAILED(hr)) return std::unexpected(hresult(hr));
    Ref<IPersistFile> file;
    hr = shell.p->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file.p));
    if (SUCCEEDED(hr)) hr = file.p->Save(link.c_str(), TRUE);
    if (FAILED(hr)) return std::unexpected(hresult(hr));
    return {};
}

void remove_desktop_shortcut(const Kit& kit) {
    std::error_code ec;
    if (has_desktop_shortcut(kit)) fs::remove(desktop_shortcut(kit), ec);
}

void repair_desktop_shortcut(const Kit& kit) {
    const fs::path link = desktop_shortcut(kit);
    std::error_code ec;
    if (link.empty() || !fs::is_regular_file(link, ec)) return;
    const Target target = target_of(link);
    if (target.path.empty() || target.arguments != arguments_for(kit)) return;
    if (fs::status(target.path, ec).type() == fs::file_type::not_found) (void)make_desktop_shortcut(kit);
}

}  // namespace qilin::launcher
