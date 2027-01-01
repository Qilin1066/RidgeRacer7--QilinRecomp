// "Play on iPad" (ios_install.hpp). Built on macOS only.
#include "ios_install.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <expected>
#include <optional>
#include <random>
#include <system_error>
#include <thread>

#include "extras.hpp"
#include "imgui.h"
#include "ios_archive.hpp"
#include "ios_transfer.hpp"
#include "kit_text.hpp"
#include "launcher_widgets.hpp"
#include "platform.hpp"
#include "process.hpp"

namespace qilin::launcher {

namespace fs = std::filesystem;

namespace {

const ImVec4 kWarning(1.0f, 0.75f, 0.35f, 1.0f);
const ImVec4 kGood(0.55f, 0.9f, 0.55f, 1.0f);
const ImVec4 kQuiet(0.7f, 0.7f, 0.7f, 1.0f);

constexpr const char* kSeeLog = " The details are in work/ios/build.log (Show build.log opens it).";
// Xcode's page in the Mac App Store.
constexpr const char* kXcodeStore = "macappstores://apps.apple.com/app/xcode/id497799835";

using Environment = std::vector<std::pair<std::string, std::string>>;

// ---- Where things are ----

fs::path ios_kit(const Kit& kit) { return kit.top / "Contents" / "Resources" / "ios-kit"; }
fs::path ios_work(const Kit& kit) { return kit.work / "ios"; }
fs::path ios_log(const Kit& kit) { return ios_work(kit) / "build.log"; }
fs::path lifted_archive(const Kit& kit) { return ios_work(kit) / "libqilin_lifted.a"; }
fs::path team_file(const Kit& kit) { return kit.user / "ios-team.txt"; }
fs::path device_file(const Kit& kit) { return kit.user / "ios-device.txt"; }
fs::path bundle_file(const Kit& kit) { return kit.user / "ios-bundle-id.txt"; }
fs::path install_file(const Kit& kit) { return kit.user / "ios-install.txt"; }

std::int64_t steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string remembered(const fs::path& file) { return std::string(trim(read_file(file).value_or(""))); }

// In the Mac's own time zone.
std::string show_time(std::int64_t when) {
    const auto t = static_cast<std::time_t>(when);
    std::tm local{};
    if (!localtime_r(&t, &local)) return "an unknown date";
    return ios::date_text(local.tm_year + 1900, local.tm_mon, local.tm_mday, local.tm_wday, local.tm_hour, local.tm_min);
}

// ---- Running Apple's tools ----

struct Ran {
    bool started = false;
    unsigned long code = 0;
    std::string text;  // what it printed (both streams)
    std::string why;   // why it didn't start
    bool ok() const { return started && code == 0; }
    std::string describe() const { return started ? describe_exit(code) : why; }
};

// Runs a tool in `cwd`, its output into `log` (and returned). `cancel` ends it, or keeps it from
// starting: a devicectl that never answers would otherwise hold the panel, and the window as it closes.
Ran run_tool(const fs::path& exe, std::vector<std::string> args, const fs::path& cwd, const Environment& env, BuildLog& log,
             const std::atomic<bool>& cancel, bool build_tool = true) {
    static std::atomic<unsigned> n{0};
    std::error_code ec;
    fs::create_directories(cwd / "logs", ec);
    const fs::path out = cwd / "logs" / ("tool-" + std::to_string(n++) + ".txt");
    Command c = tool(exe, std::move(args), cwd, out);
    c.environment = env;
    c.build_tool = build_tool;
    Ran r;
    const auto code = launcher::run(c, &cancel);
    r.started = code.has_value();
    if (code) r.code = *code;
    else r.why = code.error();
    // At most 8 MiB of it, else its end (where a tool says what stopped it): an archive's xcodebuild
    // output can run to hundreds of megabytes, all of which was read into memory.
    r.text = read_file(out, std::size_t{8} << 20).value_or("");
    if (r.text.empty()) r.text = tail(out, 4000);
    log.tool(c, out, r.describe());
    return r;
}

using ios::says;

// Starts `open`, waited for on a thread of its own (as open_with_system does), so each click of
// a button that opens something doesn't leave a zombie until the launcher ends.
void reap_when_done(const Command& c) {
    if (auto started = Process::start(c)) std::thread([process = std::move(*started)]() mutable { (void)process.wait(); }).detach();
}

void open_url(const std::string& url) {
    Command c;
    c.exe = "/usr/bin/open";
    c.args = {url};
    c.build_tool = false;
    reap_when_done(c);  // it hands the address over and ends
}

void open_xcode(const std::string& developer_dir) {
    Command c;
    c.exe = "/usr/bin/open";
    c.build_tool = false;
    // The Xcode found, or the one the system knows by its identifier.
    if (!developer_dir.empty()) c.args = {fs::path(developer_dir).parent_path().parent_path().string()};
    else c.args = {"-b", "com.apple.dt.Xcode"};
    reap_when_done(c);
}

// The Xcode apps in /Applications (Xcode.app first).
std::vector<fs::path> xcode_apps() {
    std::vector<fs::path> out;
    std::error_code ec;
    for (fs::directory_iterator it("/Applications", ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.starts_with("Xcode") && name.ends_with(".app") && fs::is_directory(it->path() / "Contents" / "Developer", ec))
            out.push_back(it->path());
    }
    std::sort(out.begin(), out.end(), [](const fs::path& a, const fs::path& b) {
        const bool a_plain = a.filename() == "Xcode.app", b_plain = b.filename() == "Xcode.app";
        return a_plain != b_plain ? a_plain : a < b;
    });
    return out;
}

// Next to the last button if `label`'s fits there (main.cpp's same_line_if_fits).
void beside(const char* label) {
    const ImGuiStyle& style = ImGui::GetStyle();
    const float right = ImGui::GetItemRectMax().x + style.ItemSpacing.x + widgets::CalcTextSize(label).x + style.FramePadding.x * 2.0f;
    if (right <= ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x) ImGui::SameLine();
}

// ---- The checks ----

void check_xcode(IosInstall::Checked& c, const fs::path& cwd, BuildLog& log, const std::atomic<bool>& cancel) {
    using S = IosInstall::XcodeState;
    Environment env;
    const auto sdk = [&] { return run_tool("/usr/bin/xcrun", {"--sdk", "iphoneos", "--show-sdk-path"}, cwd, env, log, cancel, false); };
    Ran found = sdk();
    std::error_code ec;
    const auto sdk_ok = [&](const Ran& r) { return r.ok() && fs::is_directory(fs::path(ios::printed_path(r.text)), ec); };
    if (!sdk_ok(found)) {
        // The Command Line Tools have no iOS SDK: Xcode may be there but not
        // the selected developer folder. Then every Apple tool here is run
        // with DEVELOPER_DIR, and the player is told how to select it.
        for (const fs::path& app : xcode_apps()) {
            const std::string dir = (app / "Contents" / "Developer").string();
            env = {{"DEVELOPER_DIR", dir}};
            found = sdk();
            if (sdk_ok(found) || says(found.text, "license")) {
                c.developer_dir = dir;
                c.xcode_note = app.filename().string() + " is installed but isn't the selected developer folder, so the launcher uses it "
                               "directly. To make it the one every tool uses, run this in Terminal: sudo xcode-select -s " + dir;
                break;
            }
            env.clear();
        }
    }
    if (says(found.text, "license") || (found.started && found.code == 69)) {
        c.xcode = S::Licence;
        c.xcode_message = "Xcode's licence hasn't been agreed to yet. Open Xcode once and agree to it (or run sudo xcodebuild -license in "
                          "Terminal), then click Check again.";
        return;
    }
    if (!sdk_ok(found)) {
        const bool any = !xcode_apps().empty();
        c.xcode = any ? S::Broken : S::Missing;
        c.xcode_message = any ? "Xcode is installed but has no iOS SDK. Open Xcode, and in Settings > Components install the iOS "
                                "platform, then click Check again."
                              : "Building for an iPad needs Xcode, Apple's free developer app (the command line tools aren't enough: "
                                "they have no iOS SDK). Install Xcode from the App Store (it's large: allow an hour), open it once, "
                                "then click Check again.";
        return;
    }
    c.sdk_path = ios::printed_path(found.text);
    // The licence and Xcode's first-launch setup (its components).
    const Ran licence = run_tool("/usr/bin/xcodebuild", {"-license", "check"}, cwd, env, log, cancel, false);
    if (!licence.ok()) {
        c.xcode = S::Licence;
        c.xcode_message = "Xcode's licence hasn't been agreed to yet. Open Xcode once and agree to it, then click Check again.";
        return;
    }
    const Ran first = run_tool("/usr/bin/xcodebuild", {"-checkFirstLaunchStatus"}, cwd, env, log, cancel, false);
    if (!first.ok()) {
        c.xcode = S::FirstLaunch;
        c.xcode_message = "Xcode hasn't finished setting itself up. Open Xcode once and let it install what it asks to, then click "
                          "Check again.";
        return;
    }
    // devicectl came with Xcode 15.
    const Ran devicectl = run_tool("/usr/bin/xcrun", {"--find", "devicectl"}, cwd, env, log, cancel, false);
    if (!devicectl.ok()) {
        c.xcode = S::TooOld;
        c.xcode_message = "This Xcode is too old to install on an iPad from here (it needs Xcode 15 or newer, for devicectl). Update "
                          "Xcode from the App Store, then click Check again.";
        return;
    }
    c.xcode = S::Ready;
}

// The entitlements the kit's app asks for: the keys of every .entitlements
// file in its Xcode project's folder (ios-kit/xcode), and what the kit's
// build-flags.txt says of them (ios_text.hpp's KitLayout).
void check_entitlements(IosInstall::Checked& c, const Kit& kit, BuildLog& log) {
    const fs::path kit_dir = ios_kit(kit);
    const auto flags = parse_settings(read_file(kit_dir / "build-flags.txt").value_or(""));
    if (const auto cxxflags = flags.find("cxxflags"); cxxflags != flags.end()) c.oldest_ios = ios::oldest_ios(cxxflags->second);
    const ios::KitLayout layout = ios::kit_layout(flags, kit.game);
    const fs::path project_rel = from_utf8(layout.project);
    const fs::path folder = project_rel.has_parent_path() ? kit_dir / *project_rel.begin() : kit_dir;
    c.entitlements_setting = layout.entitlements_setting;
    c.entitlements_required = layout.entitlements_required;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".entitlements") continue;
        for (std::string& key : ios::entitlement_keys(read_file(it->path()).value_or("")))
            if (std::find(c.entitlements.begin(), c.entitlements.end(), key) == c.entitlements.end()) c.entitlements.push_back(std::move(key));
    }
    if (!c.entitlements.empty())
        log.line("The app asks for entitlements: " + ios::entitlement_names(c.entitlements) +
                 (c.entitlements_required ? " (the kit says the game needs them)" : " (built without them, " + c.entitlements_setting + "=, if signing refuses them)"));
}

// What the game is without the entitlements it asked for, in a sentence.
std::string without_entitlements(const std::vector<std::string>& keys) {
    return ios::entitlements_about_memory(keys)
               ? "Without them, the iPad may give the game less memory than it asks for: if that isn't enough, the game says so when it starts."
               : "Without them, the game may not be able to do everything it would: if it can't do without them, it says so when it starts.";
}

// The kit says the game can't run without its entitlements, and `team` is
// (or looks like) a free one.
std::string paid_team_needed(const std::vector<std::string>& keys, const std::string& team) {
    return "This game's iPad app needs capabilities (" + ios::entitlement_names(keys) + ") that Apple may let only a paid Apple Developer "
           "Program team sign, and team " + team + " is (or looks like) a free one. Add the Apple ID of a paid team in Xcode > Settings > "
           "Accounts and choose it here, then try again.";
}

// Whether the game can be built with `t` at all: not with a free team when
// the kit says the game needs entitlements.
bool team_usable(const IosInstall::Checked& c, const ios::Team& t) { return c.entitlements.empty() || !c.entitlements_required || !t.likely_free(); }

void check_teams(IosInstall::Checked& c, const fs::path& cwd, const Environment& env, BuildLog& log, const std::atomic<bool>& cancel) {
    std::vector<ios::Team> teams;
    // Xcode's accounts (its settings, exported as XML).
    const fs::path exported = cwd / "xcode-settings.plist";
    std::error_code ec;
    fs::remove(exported, ec);
    if (run_tool("/usr/bin/defaults", {"export", "com.apple.dt.Xcode", exported.string()}, cwd, env, log, cancel, false).ok() &&
        run_tool("/usr/bin/plutil", {"-convert", "xml1", exported.string()}, cwd, env, log, cancel, false).ok()) {
        for (ios::Team& t : ios::xcode_teams(read_file(exported).value_or(""))) ios::add_team(teams, std::move(t));
    }
    fs::remove(exported, ec);
    // The keychain's development identities, and their certificates' teams.
    const Ran listed = run_tool("/usr/bin/security", {"find-identity", "-v", "-p", "codesigning"}, cwd, env, log, cancel, false);
    const std::vector<ios::Identity> identities = ios::parse_identities(listed.text);
    std::vector<ios::Subject> subjects;
    std::vector<std::string> asked;
    for (const ios::Identity& id : identities) {
        if (std::find(asked.begin(), asked.end(), id.name) != asked.end()) continue;
        asked.push_back(id.name);
        const Ran pem = run_tool("/usr/bin/security", {"find-certificate", "-a", "-p", "-c", id.name}, cwd, env, log, cancel, false);
        for (ios::Subject& s : ios::pem_subjects(pem.text)) subjects.push_back(std::move(s));
    }
    for (ios::Team& t : ios::identity_teams(identities, subjects)) ios::add_team(teams, std::move(t));
    c.teams = std::move(teams);
    const char* which = c.entitlements.empty()      ? "a free one works"
                        : c.entitlements_required ? "for this game, one in the paid Apple Developer Program"
                                                  : "a free one works, though this game's app may then be built without some capabilities it asks for";
    if (c.teams.empty())
        c.team_message = "Xcode has no Apple ID to sign the game with. Open Xcode, then Xcode > Settings > Accounts, click + and add your "
                         "Apple ID (" + std::string(which) + "), then click Check again.";
}

void check_devices(IosInstall::Checked& c, const fs::path& cwd, const Environment& env, BuildLog& log, const std::atomic<bool>& cancel) {
    const fs::path json = cwd / "devices.json";
    std::error_code ec;
    fs::remove(json, ec);
    const Ran listed = run_tool("/usr/bin/xcrun", {"devicectl", "list", "devices", "--json-output", json.string()}, cwd, env, log, cancel, false);
    const auto text = read_file(json);
    fs::remove(json, ec);
    if (!listed.ok() || !text) {
        c.device_message = "Xcode's device tool (devicectl) didn't answer (" + listed.describe() + "). Open Xcode once, then click Check again.";
        return;
    }
    auto devices = ios::parse_devices(*text);
    if (!devices) {
        c.device_message = "Xcode's device tool gave an answer the launcher can't read (" + devices.error() + "). Look for an update of this download, or "
                           "click Check again.";
        return;
    }
    c.devices = std::move(*devices);
}

std::string device_advice(const ios::Device& d, int oldest_ios) {
    if (d.too_old(oldest_ios))
        return d.name + " has iOS " + d.os_version + ", and the game needs iOS " + std::to_string(oldest_ios) + " or newer. Update it under Settings > "
               "General > Software Update; if no newer version is offered there, it can't run the game.";
    if (!d.reachable())
        return d.name + " isn't connected. Plug it into this Mac with a cable and unlock it. (Once it has been set up over a cable, being "
                        "on the same Wi-Fi network as this Mac is enough.)";
    if (!d.paired())
        return "Unlock " + d.name + " and tap Trust when it asks whether to trust this computer, then enter its passcode.";
    if (!d.developer_mode_on())
        return "Turn on Developer Mode on " + d.name + ": Settings > Privacy & Security > Developer Mode (near the bottom). It restarts; "
               "after that, unlock it and confirm. If Developer Mode isn't listed, open Xcode with " + d.name +
               " plugged in (Window > Devices and Simulators), then look again.";
    return {};
}

std::string describe_device(const ios::Device& d) {
    std::string s = d.name;
    std::string about = d.model;
    if (!d.os_version.empty()) about += std::string(about.empty() ? "" : ", ") + (d.device_type == "iPad" ? "iPadOS " : "iOS ") + d.os_version;
    if (d.transport == "localNetwork") about += std::string(about.empty() ? "" : ", ") + "over Wi-Fi";
    if (!about.empty()) s += " (" + about + ")";
    return s;
}

std::string describe_team(const ios::Team& t) {
    std::string s = t.name.empty() ? t.id : t.name + " (" + t.id + ")";
    if (t.known_free) s += t.free ? ", free: apps last 7 days" : ", paid membership";
    return s;
}

// The bundle identifier, made once per player and game.
std::string bundle_id(const Kit& kit) {
    const std::string have = remembered(bundle_file(kit));
    if (ios::valid_bundle_id(have)) return have;
    std::random_device entropy;
    const std::string made = ios::make_bundle_id(kit.game, static_cast<std::uint32_t>(entropy()));
    (void)write_file(bundle_file(kit), made + "\n");
    return made;
}

}  // namespace

// ---- The panel ----

IosInstall::~IosInstall() { stop(); }

bool IosInstall::available(const Kit& kit) {
    std::error_code ec;
    return kit.top.extension() == ".app" && fs::is_regular_file(ios_kit(kit) / "build-flags.txt", ec);
}

void IosInstall::stop() {
    cancel_ = true;
    if (worker_.joinable()) worker_.join();
}

void IosInstall::open(const Kit& kit, const fs::path& disc) {
    open_ = true;
    disc_ = disc;
    {
        const std::lock_guard lock(mutex_);
        install_ = ios::parse_install(read_file(install_file(kit)).value_or(""));
        if (team_.empty()) team_ = remembered(team_file(kit));
        if (device_.empty()) device_ = remembered(device_file(kit));
        result_.clear();
        failed_ = false;
    }
    check_due_ = true;  // (draw() starts it: one left with Back may still be ending)
}

void IosInstall::look_again() {
    if (!open_ || working()) return;
    const std::lock_guard lock(mutex_);
    if (checked_.done && (checked_.xcode != XcodeState::Ready || checked_.teams.empty())) check_due_ = true;
}

void IosInstall::run(const Kit& kit, Task task) {
    if (task_ != Task::None) return;
    if (worker_.joinable()) worker_.join();
    cancel_ = false;
    task_ = task;
    worker_ = std::thread([this, kit, task] {
        if (task == Task::Checking || task == Task::Devices) check(kit, task == Task::Devices);
        else {
            build(kit, task == Task::Reinstalling);
            const std::lock_guard lock(mutex_);
            devices_due_ = failed_;
        }
        if (task == Task::Checking || task == Task::Devices) devices_checked_ = steady_ms();
        task_ = Task::None;
    });
}

void IosInstall::check(const Kit& kit, bool devices_only) {
    std::error_code ec;
    const fs::path cwd = ios_work(kit);
    fs::create_directories(cwd, ec);
    BuildLog log(cwd / (devices_only ? "devices.log" : "checks.log"));
    Checked c;
    if (devices_only) {
        const std::lock_guard lock(mutex_);
        c = checked_;
        c.devices.clear();
        c.device_message.clear();
    } else {
        check_entitlements(c, kit, log);
        check_xcode(c, cwd, log, cancel_);
    }
    const Environment env = c.developer_dir.empty() ? Environment{} : Environment{{"DEVELOPER_DIR", c.developer_dir}};
    if (c.xcode == XcodeState::Ready) {
        if (!devices_only) check_teams(c, cwd, env, log, cancel_);
        check_devices(c, cwd, env, log, cancel_);
    }
    if (cancel_) return;  // (left with Back, or closing: what was found is only half of it)
    c.done = true;
    const std::string saved_team = remembered(team_file(kit)), saved_device = remembered(device_file(kit));
    const std::lock_guard lock(mutex_);
    checked_ = std::move(c);
    // What is chosen, was chosen before, or was installed with, if it's there; else the only team and
    // the first ready device. (A check that found nothing for once doesn't lose the choice.)
    team_ = ios::choose_team(checked_.teams, {team_, saved_team, install_ ? install_->team : std::string()});
    device_ = ios::choose_device(checked_.devices, {device_, saved_device, install_ ? install_->device : std::string()});
}

void IosInstall::build(const Kit& kit, bool reinstall) {
    const StayAwake awake;
    step_ = Step::Preparing;
    std::error_code ec;
    const fs::path work = kit.work;
    const fs::path here = ios_work(kit);
    fs::create_directories(here / "logs", ec);
    ios::remove_stale_archive_stages(here);
    BuildLog log(ios_log(kit));
    Checked c;
    std::string team, device_id;
    std::optional<ios::Install> before;
    {
        const std::lock_guard lock(mutex_);
        c = checked_;
        before = install_;
        team = team_;
        device_id = device_;
        result_.clear();
        failed_ = false;
        show_log_ = false;
    }
    const auto device_it = std::find_if(c.devices.begin(), c.devices.end(), [&](const ios::Device& d) { return d.identifier == device_id; });
    const ios::Device device = device_it != c.devices.end() ? *device_it : ios::Device{};
    const Environment env = c.developer_dir.empty() ? Environment{} : Environment{{"DEVELOPER_DIR", c.developer_dir}};
    const auto finish = [&](std::string message, bool failed, bool details) {
        log.line((failed ? "Stopped: " : "Done: ") + message);
        const std::lock_guard lock(mutex_);
        result_ = std::move(message);
        failed_ = failed;
        show_log_ = details;
        step_ = failed ? Step::Idle : Step::Done;
    };
    log.line(kit.title + " QilinRecomp " + kit.version + ": " + (reinstall ? "reinstalling on " : "building for ") + describe_device(device));
    log.line("Team: " + team);
    if (team.empty() || device.identifier.empty()) return finish("Choose a team and a device first.", true, false);
    // A free team and an app that asks for entitlements (ios_text.hpp's
    // KitLayout): if the game needs them, say so before building.
    const auto team_it = std::find_if(c.teams.begin(), c.teams.end(), [&](const ios::Team& t) { return t.id == team; });
    const bool free_team = team_it != c.teams.end() && team_it->likely_free();
    if (!c.entitlements.empty()) {
        log.line("The app asks for entitlements: " + ios::entitlement_names(c.entitlements) + "; the team is " +
                 (team_it == c.teams.end() || (!team_it->known_free && !free_team) ? "not known to be free or paid"
                  : free_team                                                       ? "a free one"
                                                                                    : "a paid one"));
        if (c.entitlements_required && free_team) return finish(paid_team_needed(c.entitlements, team), true, false);
    }

    // The iOS kit's parts (ios-kit/build-flags.txt: ios_text.hpp's KitLayout).
    const fs::path kit_dir = ios_kit(kit);
    const auto flag_text = read_file(kit_dir / "build-flags.txt");
    if (!flag_text) return finish("This download's iOS kit has no build-flags.txt. Download the game again.", true, false);
    const auto vars = parse_settings(*flag_text);
    const ios::KitLayout layout = ios::kit_layout(vars, kit.game);
    const fs::path kit_library = kit_dir / from_utf8(layout.kit_library);
    const fs::path project_source = kit_dir / from_utf8(layout.project);
    const fs::path game_library = layout.game_library.empty() ? fs::path() : kit_dir / from_utf8(layout.game_library);
    if (!fs::is_regular_file(kit_library, ec) || !fs::is_directory(project_source, ec) ||
        (!game_library.empty() && !fs::is_regular_file(game_library, ec)))
        return finish("This download's iOS kit is incomplete (" + layout.kit_library + ", " + layout.project +
                          (game_library.empty() ? std::string() : ", " + layout.game_library) + "). Download the game again.",
                      true, false);
    const std::string bundle = bundle_id(kit);
    log.line("Bundle identifier: " + bundle);
    const auto selected_disc = show(disc_);
    const bool same_target = before && ios::same_transfer_target(*before, device.identifier, bundle, selected_disc);
    const auto local = fs::status(disc_, ec);
    const bool source_missing = ec == std::errc::no_such_file_or_directory || (!ec && local.type() == fs::file_type::not_found);
    if (source_missing && !(reinstall && same_target) && !disc_.empty())
        return finish("Your " + kit.input_noun + " isn't at " + selected_disc + " any more. Connect its drive, or go back and choose it again; then try again.",
                      true, false);
    std::optional<ios::TransferPlan> transfer;
    fs::path extra;
    if (!reinstall || !same_target || !source_missing) {
        // What the game reads beside its folder on this Mac (a PS3's fonts, in RPCS3's folder): the iPad has no such place.
        extra = ios_extra(kit, disc_);
        if (!extra.empty()) log.line("Copied with it: " + show(extra) + " as " + kit.ios_extra_folder);
        auto plan = ios::plan_transfer(disc_, extra, kit.ios_extra_folder);
        if (!plan) return finish(plan.error(), true, false);
        transfer = std::move(*plan);
    }
    if (cancel_) return finish("The build was stopped.", true, false);
    const fs::path archive = lifted_archive(kit);
    const auto versions = run_tool("/usr/bin/xcrun", {"--sdk", "iphoneos", "clang++", "--version"}, here, env, log, cancel_);
    if (cancel_) return finish("The build was stopped.", true, false);
    if (!versions.ok() || trim(versions.text).empty())
        return finish("The iOS compiler didn't start (" + versions.describe() + ")." + kSeeLog, true, true);
    const auto headers = ios::archive_tree_digest(kit_dir / "include");
    const auto sources = ios::archive_tree_digest(work / "gen");
    if (!headers) return finish(headers.error(), true, false);
    if (!sources) return finish(sources.error(), true, false);
    const auto desktop_stamp = read_file(work / "built-with.txt", 8192);
    Sha256 fingerprint;
    for (const auto& part : {kit.game, *flag_text, c.developer_dir, c.sdk_path, versions.text, *headers, desktop_stamp.value_or("")})
        fingerprint.add(sha256_hex(part));
    if (!game_library.empty()) {
        const auto library_digest = sha256_file(game_library);
        if (!library_digest) return finish(library_digest.error(), true, false);
        fingerprint.add(*library_digest);
    }
    const auto recipe = fingerprint.hex();
    const bool allow_missing_sources = desktop_stamp && !desktop_stamp->empty();
    const bool reuse_archive = reinstall && ios::reusable_lifted_archive(archive, recipe, *sources, allow_missing_sources);

    if (!reuse_archive) {
        // The lifted C++ of the Mac build (work/gen, subfolders too), compiled for iOS.
        bool have_sources = false;
        for (fs::recursive_directory_iterator it(work / "gen", ec), end; !ec && it != end && !have_sources; it.increment(ec))
            have_sources = it->path().extension() == ".cpp";
        if (!have_sources)
            return finish("The game's recompiled code isn't there yet: build the game for this Mac first (Back, then Build again from "
                          "scratch), then try again.",
                          true, false);
        step_ = Step::Compiling;
        compile_.stage = Stage::Compiling;
        compile_.done = 0;
        compile_.total = 0;
        compile_.cached = 0;
        auto it = vars.find("cxxflags");
        std::vector<std::string> cxxflags = it == vars.end() ? std::vector<std::string>{} : split_flags(it->second, kit_dir.string(), kit.game);
        // The kit's flags name the target; if they don't, the device's processor.
        if (std::none_of(cxxflags.begin(), cxxflags.end(), [](const std::string& f) { return f == "-arch" || f == "-target" || f.starts_with("--target="); }))
            cxxflags.insert(cxxflags.end(), {"-arch", "arm64"});
        cxxflags.push_back("-Igen");
        CompileJob job;
        job.cwd = work;
        job.obj = "ios/obj";
        job.logs = here / "logs";
        job.cache = kit.ios_cache();
        job.compiler = "/usr/bin/xcrun";
        job.compiler_args = {"--sdk", "iphoneos", "clang++"};
        job.cxxflags = cxxflags;
        job.environment = env;
        job.target = "target\nios-arm64\nsdk\n" + c.sdk_path + "\n";
        job.include = kit_dir / "include";
        job.memory_mb = kit.compile_memory_mb;
        job.see_log = kSeeLog;
        const auto objects = compile_lifted(job, log, compile_, cancel_);
        if (!objects) return finish(objects.error(), true, objects.error() != "The build was stopped.");
        trim_cache(job.cache, 2ull << 30);
        log.line("Compiled for iOS: " + std::to_string(compile_.cached.load()) + " of " + std::to_string(compile_.total.load()) +
                 " files from the cache.");

        step_ = Step::Archiving;
        const auto stage = ios::reserve_archive_stage(here);
        if (!stage) return finish("Can't stage the iOS archive: " + stage.error() + ".", true, false);
        const ios::ArchiveStage cleanup{*stage};
        const auto staged = *stage / archive.filename();
        std::vector<std::string> args = {"libtool", "-static", "-no_warning_for_no_symbols", "-o", staged.string()};
        args.insert(args.end(), objects->begin(), objects->end());
        if (!game_library.empty()) args.push_back(game_library.string());  // the game's own part, merged in (KitLayout's game_lib)
        const Ran archived = run_tool("/usr/bin/xcrun", args, work, env, log, cancel_);
        if (cancel_) return finish("The build was stopped.", true, false);
        if (says(archived.text, ios::kDiskFull)) return finish(ios::kMacFull, true, true);
        if (!archived.ok())
            return finish("Making the game's library for iOS failed (" + archived.describe() + ")." + kSeeLog, true, true);
        const auto final_sources = ios::archive_tree_digest(work / "gen");
        if (!final_sources || *final_sources != *sources)
            return finish("The recompiled files changed while building the iOS archive. Try again.", true, false);
        const auto saved = ios::publish_lifted_archive(staged, archive, recipe, *sources);
        if (!saved) return finish(saved.error() + kSeeLog, true, true);
    }
    if (cancel_) return finish("The build was stopped.", true, false);

    // The Xcode project, copied out of the app (xcodebuild writes beside a
    // project, and the app is sealed), built and signed with the player's team.
    step_ = Step::Signing;
    const fs::path project_rel = from_utf8(layout.project);
    const fs::path copy_from = project_rel.has_parent_path() ? kit_dir / *project_rel.begin() : project_source;
    const fs::path copy_to = here / (project_rel.has_parent_path() ? *project_rel.begin() : project_rel.filename());
    fs::remove_all(copy_to, ec);
    if (ec) return finish("Can't remove the previous Xcode project: " + ec.message() + ".", true, false);
    fs::copy(copy_from, copy_to, fs::copy_options::recursive, ec);
    if (ec) return finish("Can't copy the Xcode project to " + show(here) + ": " + ec.message() + ".", true, false);
    const fs::path project = here / project_rel;
    const fs::path derived = here / "DerivedData";
    const fs::path products = derived / "Build" / "Products" / (layout.configuration + "-iphoneos");
    fs::remove_all(products, ec);
    if (ec) return finish("Can't remove the previous iOS build products: " + ec.message() + ".", true, false);
    std::vector<std::string> args = {"-project", project.string(), "-scheme", layout.scheme, "-configuration", layout.configuration,
                                     "-destination", device.udid.empty() ? std::string("generic/platform=iOS") : "platform=iOS,id=" + device.udid,
                                     "-derivedDataPath", derived.string(), "-allowProvisioningUpdates", "-allowProvisioningDeviceRegistration",
                                     "DEVELOPMENT_TEAM=" + team, "PRODUCT_BUNDLE_IDENTIFIER=" + bundle, "CODE_SIGN_STYLE=Automatic",
                                     layout.lifted_setting + "=" + archive.string(), layout.kit_setting + "=" + kit_library.string(),
                                     "QILIN_IOS_KIT=" + kit_dir.string()};
    // The game's own settings (game.txt's ios_settings: a download with
    // several games names each one's app here).
    args.insert(args.end(), kit.ios_settings.begin(), kit.ios_settings.end());
    args.push_back("build");
    Ran built = run_tool("/usr/bin/xcodebuild", args, here, env, log, cancel_);
    if (cancel_) return finish("The build was stopped.", true, false);
    const auto built_app = [&] {
        fs::path found;
        for (fs::directory_iterator it(products, ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".app") found = it->path();
        return found;
    };
    fs::path app = built_app();
    // Entitlements a free team may not be able to sign (Apple's rules for
    // which ones it may aren't something the launcher can know): with a free
    // team, or when Xcode said so, built again without them, unless the kit
    // says the game needs them.
    std::string without;
    if ((!built.ok() || app.empty()) && !c.entitlements.empty()) {
        const bool refused = ios::entitlement_refused(built.text, c.entitlements);
        if (c.entitlements_required) {
            if (refused) return finish(paid_team_needed(c.entitlements, team) + kSeeLog, true, true);
        } else if (refused || free_team) {
            log.line(std::string(refused ? "Xcode refused the entitlements" : "The free team's build failed") + ": building again without them (" +
                     c.entitlements_setting + "=).");
            std::vector<std::string> again = args;
            again.insert(again.end() - 1, c.entitlements_setting + "=");
            fs::remove_all(products, ec);
            if (ec) return finish("Can't clear the iOS build products before retrying: " + ec.message() + ".", true, false);
            built = run_tool("/usr/bin/xcodebuild", again, here, env, log, cancel_);
            if (cancel_) return finish("The build was stopped.", true, false);
            app = built_app();
            if (built.ok() && !app.empty()) without = ios::entitlement_names(c.entitlements);
        }
    }
    if (!built.ok() && ios::identifier_taken(built.text)) {
        if (!before || before->bundle_id != bundle) {  // nothing installed with it, so no saves to lose
            fs::remove(bundle_file(kit), ec);
            return finish(std::string("The app's identifier belongs to another Apple ID already. Try again: a new one is made for you.") + kSeeLog, true, true);
        }
        if (before->team != team)
            return finish("The game was installed with team " + before->team + ", and Apple lets no other team sign that app. Choose that team above; if it "
                          "isn't there, add its Apple ID in Xcode > Settings > Accounts, then click Check again." + kSeeLog, true, true);
    }
    if (!built.ok() || app.empty()) return finish(ios::build_failure(built.text, team, device.name) + kSeeLog, true, true);

    // The profile Xcode made: until when the app opens.
    ios::Install record;
    record.installed = unix_now();
    record.team = team;
    record.device = device.identifier;
    record.device_name = device.name;
    record.bundle_id = bundle;
    record.app = app.string();
    record.without = without;
    {
        const fs::path decoded = here / "profile.plist";
        fs::remove(decoded, ec);
        const Ran cms = run_tool("/usr/bin/security", {"cms", "-D", "-i", (app / "embedded.mobileprovision").string(), "-o", decoded.string()}, here,
                                 env, log, cancel_);
        const auto profile = ios::parse_profile(read_file(decoded).value_or(""));
        if (cms.ok() && profile) {
            record.expires = profile->expires;
            record.short_lived = profile->short_lived();
            log.line("Profile: " + profile->name + ", team " + profile->team_id + ", until " + show_time(profile->expires));
        } else {
            log.line("The profile's expiry can't be read: " + (profile ? std::string("security cms failed") : profile.error()));
        }
    }

    // Installed (over an earlier one: its Documents, the disc and saves, stay).
    step_ = Step::Installing;
    const Ran installed = run_tool("/usr/bin/xcrun", {"devicectl", "device", "install", "app", "--device", device.identifier, app.string()}, here,
                                   env, log, cancel_);
    if (cancel_) return finish("The build was stopped.", true, false);
    if (!installed.ok()) return finish(ios::install_failure(installed.text, device.name) + kSeeLog, true, true);
    // Said and kept at once: it opens until its new date though the copy below fails or is stopped.
    const auto keep = [&]() -> std::expected<void, std::string> {
        {
            const std::lock_guard lock(mutex_);
            install_ = record;
        }
        return write_file(install_file(kit), ios::format_install(record));
    };
    record = ios::installed_over(std::move(record), before);
    if (const auto kept = keep(); !kept) log.line("The install's record can't be saved yet: " + kept.error());
    const auto in_documents = [&]() -> std::optional<std::vector<ios::RemoteFile>> {
        const fs::path json = here / "documents.json";
        fs::remove(json, ec);
        const Ran there = run_tool("/usr/bin/xcrun", {"devicectl", "device", "info", "files", "--device", device.identifier, "--domain-type",
                                                      "appDataContainer", "--domain-identifier", bundle, "--subdirectory", "Documents",
                                                      "--json-output", json.string()},
                                   here, env, log, cancel_);
        const auto answer = read_file(json);
        fs::remove(json, ec);
        if (!there.ok() || !answer) return std::nullopt;
        return ios::parse_remote_files(*answer);
    };
    std::string without_disc;
    if (transfer) {
        step_ = Step::CheckingFiles;
        const auto game = ios::transfer_contents(*transfer, &cancel_), extras = ios::transfer_contents(*transfer, &cancel_, true);
        if (cancel_) return finish("The copy was stopped.", true, false);
        if (!game) return finish(game.error(), true, false);
        if (!extras) return finish(extras.error(), true, false);
        const std::vector<ios::RemoteFile> remote = in_documents().value_or(std::vector<ios::RemoteFile>{});
        if (cancel_) return finish("The copy was stopped.", true, false);
        copy_count_ = static_cast<int>(transfer->files.size());
        copy_total_ = transfer->total;
        copy_done_ = 0;
        copy_index_ = 0;
        step_ = Step::Copying;
        std::uint64_t done = 0;
        const auto at = [&](const ios::TransferFile& file) {
            done = 0;
            int index = 1;
            for (const auto& each : transfer->files) {
                if (&each == &file) break;
                done += each.size;
                ++index;
            }
            copy_done_ = done;
            copy_index_ = index;
            const std::lock_guard lock(mutex_);
            copying_ = file.destination;
        };
        const auto present = [&](const ios::TransferFile& file) {
            at(file);
            if (!ios::already_there(remote, file.destination, file.size)) return false;
            log.line("Already on the device: Documents/" + file.destination);
            return true;
        };
        const auto copy = [&](const ios::TransferFile& file) -> std::expected<void, std::string> {
            at(file);
            if (cancel_) return std::unexpected("The copy was stopped.");
            const Ran copied = run_tool("/usr/bin/xcrun", {"devicectl", "device", "copy", "to", "--device", device.identifier, "--domain-type",
                                                           "appDataContainer", "--domain-identifier", bundle, "--source",
                                                           file.source.string(), "--destination", "Documents/" + file.destination},
                                       here, env, log, cancel_);
            if (copied.ok()) return {};
            std::string why = ios::install_failure(copied.text, device.name);
            if (why.starts_with("Installing")) why = "Copying the " + kit.input_noun + " to " + device.name + " failed. Unplug it, plug it in again and unlock it, then try again.";
            return std::unexpected(why + kSeeLog);
        };
        const auto note = [&]() -> std::expected<void, std::string> {
            if (const auto kept = keep(); !kept) return std::unexpected("Can't update the previous transfer record (" + kept.error() + ").");
            return {};
        };
        const auto unchanged = [&] {
            const auto now = ios::plan_transfer(disc_, extra, kit.ios_extra_folder);
            return now && now->fingerprint == transfer->fingerprint;
        };
        const auto copied = ios::copy_transfer(*transfer, *game, *extras, selected_disc, same_target ? &*before : nullptr, record, present, copy, note, unchanged);
        if (cancel_) return finish("The copy was stopped.", true, false);
        if (!copied) return finish(copied.error(), true, true);
        copy_done_ = transfer->total;
        step_ = Step::VerifyingFiles;
        // What changed meanwhile isn't noted as copied.
        const auto changed = [&](bool games_own) {
            if (games_own) record.disc.clear(), record.transfer_fingerprint.clear();
            else record.extra_fingerprint.clear();
            if (const auto kept = keep(); !kept) log.line("The install's record can't be saved: " + kept.error());
            return finish("The game files changed during the transfer. Choose them again and retry.", true, false);
        };
        const auto final_plan = ios::plan_transfer(disc_, extra, kit.ios_extra_folder);
        if (!final_plan || final_plan->fingerprint != transfer->fingerprint) return changed(true);
        if (final_plan->extra_fingerprint != transfer->extra_fingerprint) return changed(false);
        const auto final_game = ios::transfer_contents(*final_plan, &cancel_), final_extras = ios::transfer_contents(*final_plan, &cancel_, true);
        if (cancel_) return finish("The copy was stopped.", true, false);
        if (!final_game) return finish(final_game.error(), true, false);
        if (!final_extras) return finish(final_extras.error(), true, false);
        if (*final_game != *game) return changed(true);
        if (*final_extras != *extras) return changed(false);
        record.disc = selected_disc;
        record.transfer_fingerprint = *game;
        record.extra_fingerprint = *extras;
    } else {
        // The game's files aren't here to be copied: those copied before serve, unless the app was deleted, and they with it.
        step_ = Step::CheckingFiles;
        const auto remote = in_documents();
        if (cancel_) return finish("The copy was stopped.", true, false);
        if (!remote || !ios::copy_still_there(*remote, selected_disc)) {
            // (An empty list may only be one that can't be read: the record stays then.)
            if (remote && !remote->empty()) {
                record.disc.clear();
                record.transfer_fingerprint.clear();
                record.extra_fingerprint.clear();
            }
            without_disc = " But the " + kit.input_noun + " wasn't seen on it (deleting the app deletes that too), and isn't at " + selected_disc +
                           " any more to be copied. If the game asks for it, connect its drive or choose it again, then install once more.";
        }
    }

    const auto saved = keep();
    if (!saved) return finish("The game is installed, but its install record couldn't be saved (" + saved.error() + ").", true, true);
    if (!without_disc.empty()) return finish("The game is installed on " + device.name + "." + without_disc, true, false);
    if (without.empty()) return finish("The game is installed on " + device.name + ".", false, false);
    finish("The game is installed on " + device.name + ", without the capabilities its app asks for (" + without + "): Xcode couldn't sign them "
           "with team " + team + " (Apple may offer them only to a paid Apple Developer Program team). " + without_entitlements(c.entitlements),
           false, false);
}

void IosInstall::draw_progress(const Kit& kit) {
    std::string label;
    float fraction = 0;
    switch (step_.load()) {
        case Step::Idle:
        case Step::Done: return;
        case Step::Preparing: label = "Getting ready"; break;
        case Step::Compiling: {
            const int done = compile_.done, total = compile_.total;
            label = total ? "Compiling for iPad: " + std::to_string(done) + " of " + std::to_string(total) : std::string("Compiling for iPad");
            fraction = 0.02f + 0.6f * (total ? static_cast<float>(done) / static_cast<float>(total) : 0.0f);
            break;
        }
        case Step::Archiving:
            label = "Making the game's library";
            fraction = 0.63f;
            break;
        case Step::Signing:
            label = "Building and signing the app with Xcode";
            fraction = 0.66f;
            break;
        case Step::Installing:
            label = "Installing on the device";
            fraction = 0.72f;
            break;
        case Step::CheckingFiles:
            label = "Checking the " + kit.input_noun + "'s files";
            fraction = 0.75f;
            break;
        case Step::Copying: {
            std::string name;
            {
                const std::lock_guard lock(mutex_);
                name = copying_;
            }
            const std::uint64_t done = copy_done_, total = copy_total_;
            label = "Copying the " + kit.input_noun + ": " + name + " (" + std::to_string(copy_index_.load()) + " of " + std::to_string(copy_count_.load()) + ", " +
                    show_bytes(done) + " of " + show_bytes(total) + ")";
            fraction = 0.76f + 0.22f * (total ? static_cast<float>(static_cast<double>(done) / static_cast<double>(total)) : 0.0f);
            break;
        }
        case Step::VerifyingFiles:
            label = "Checking the " + kit.input_noun + "'s files once more";
            fraction = 0.99f;
            break;
    }
    widgets::ProgressBar(fraction, ImVec2(-1, 0), label.c_str());
    widgets::TextColored(kQuiet, "Keep the device plugged in and unlocked. Closing this window stops it.");
    if (step_ == Step::Signing)
        widgets::TextColored(kQuiet, "If macOS asks for your keychain's password (for codesign), enter your Mac's password and click Always Allow.");
    if (cancel_) widgets::Text("Stopping...");
    else if (widgets::Button("Stop")) cancel_ = true;
}

void IosInstall::draw_checks(const Kit& kit, const Checked& c, const std::string& team, const std::string& device, bool settled) {
    const auto status = [](bool ok, const char* what) {
        widgets::TextColored(ok ? kGood : kWarning, "%s %s", ok ? "[ready]" : "[to do]", what);
    };
    const auto warn = [](const std::string& text) { widgets::TextColored(kWarning, "%s", text.c_str()); };

    // 1. Xcode.
    status(c.xcode == XcodeState::Ready, "Xcode");
    ImGui::Indent();
    if (c.xcode == XcodeState::Ready) {
        widgets::TextColored(kQuiet, "The iOS SDK: %s", c.sdk_path.c_str());
    } else {
        warn(c.xcode_message);
        if (c.xcode == XcodeState::Missing && widgets::Button("Install Xcode from the App Store")) open_url(kXcodeStore);
        if ((c.xcode == XcodeState::FirstLaunch || c.xcode == XcodeState::Licence || c.xcode == XcodeState::Broken) && widgets::Button("Open Xcode"))
            open_xcode(c.developer_dir);
        if (c.xcode == XcodeState::TooOld && widgets::Button("Update Xcode in the App Store")) open_url(kXcodeStore);
    }
    if (!c.xcode_note.empty()) widgets::TextColored(kQuiet, "%s", c.xcode_note.c_str());
    ImGui::Unindent();
    if (c.xcode != XcodeState::Ready) return;

    // 2. The team.
    const auto chosen_team = std::find_if(c.teams.begin(), c.teams.end(), [&](const ios::Team& t) { return t.id == team; });
    const bool team_ok = chosen_team != c.teams.end() && team_usable(c, *chosen_team);
    status(team_ok, "Your Apple ID's team");
    ImGui::Indent();
    if (c.teams.empty()) {
        warn(c.team_message);
        if (widgets::Button("Open Xcode")) open_xcode(c.developer_dir);
    } else if (c.teams.size() == 1) {
        widgets::Text("%s", describe_team(c.teams[0]).c_str());
    } else {
        if (chosen_team == c.teams.end()) widgets::Text("Choose the team to sign the game with:");
        ImGui::BeginDisabled(!settled);
        for (const ios::Team& t : c.teams) {
            ImGui::PushID(t.id.c_str());
            if (widgets::RadioButton(describe_team(t).c_str(), t.id == team)) {
                const std::lock_guard lock(mutex_);
                team_ = t.id;
                (void)write_file(team_file(kit), t.id + "\n");
            }
            ImGui::PopID();
        }
        ImGui::EndDisabled();
    }
    // The app asks for entitlements and this team looks free.
    if (chosen_team != c.teams.end() && !c.entitlements.empty() && chosen_team->likely_free()) {
        const std::string asked = ios::entitlement_names(c.entitlements);
        if (c.entitlements_required) {
            warn(paid_team_needed(c.entitlements, chosen_team->id));
            if (widgets::Button("Open Xcode")) open_xcode(c.developer_dir);
        } else {
            widgets::TextColored(kQuiet, "%s", ("This game's iPad app asks for capabilities (" + asked + ") that a free team may not be able to sign. If "
                                                "Xcode refuses them, the app is built again without them. " + without_entitlements(c.entitlements)).c_str());
        }
    }
    ImGui::Unindent();

    // 3. The device.
    const auto chosen = std::find_if(c.devices.begin(), c.devices.end(), [&](const ios::Device& d) { return d.identifier == device; });
    const bool device_ok = chosen != c.devices.end() && chosen->ready() && !chosen->too_old(c.oldest_ios);
    status(device_ok, "Your iPad (or iPhone)");
    ImGui::Indent();
    if (!c.device_message.empty()) {
        warn(c.device_message);
    } else if (c.devices.empty()) {
        warn("No iPad or iPhone is connected. Plug it into this Mac with a cable, unlock it, and tap Trust if it asks whether to trust "
             "this computer.");
    } else {
        if (c.devices.size() > 1) {
            ImGui::BeginDisabled(!settled);
            for (const ios::Device& d : c.devices) {
                ImGui::PushID(d.identifier.c_str());
                if (widgets::RadioButton(describe_device(d).c_str(), d.identifier == device)) {
                    const std::lock_guard lock(mutex_);
                    device_ = d.identifier;
                    (void)write_file(device_file(kit), d.identifier + "\n");
                }
                ImGui::PopID();
            }
            ImGui::EndDisabled();
        } else {
            widgets::Text("%s", describe_device(c.devices[0]).c_str());
        }
        if (chosen != c.devices.end() && !device_ok) warn(device_advice(*chosen, c.oldest_ios));
    }
    ImGui::Unindent();
}

bool IosInstall::draw(const Kit& kit, const fs::path& disc) {
    if (!open_) return false;
    if (task_ == Task::None) {
        if (!disc.empty()) disc_ = disc;  // (another may have been dropped on the window since)
        if (std::exchange(check_due_, false)) run(kit, Task::Checking);
    }
    const bool idle = task_ == Task::None;
    // While a device is missing, it's looked for again every few seconds: nothing in the panel waits for that.
    const bool settled = idle || task_ == Task::Devices;
    Checked c;
    std::string team, device, result;
    std::optional<ios::Install> install;
    bool failed = false, details = false;
    {
        const std::lock_guard lock(mutex_);
        c = checked_;
        team = team_;
        device = device_;
        install = install_;
        result = result_;
        failed = failed_;
        details = show_log_;
    }
    const auto chosen = std::find_if(c.devices.begin(), c.devices.end(), [&](const ios::Device& d) { return d.identifier == device; });
    const bool device_ready = chosen != c.devices.end() && chosen->ready() && !chosen->too_old(c.oldest_ios);
    const bool team_ready = std::any_of(c.teams.begin(), c.teams.end(), [&](const ios::Team& t) { return t.id == team && team_usable(c, t); });
    const bool all_ready = c.done && c.xcode == XcodeState::Ready && team_ready && device_ready;
    if (idle && c.done && c.xcode == XcodeState::Ready && (devices_due_ || (!device_ready && steady_ms() - devices_checked_ > 4000))) {
        devices_due_ = false;
        run(kit, Task::Devices);
    }

    const ImGuiStyle& style = ImGui::GetStyle();
    ImGui::PushFont(nullptr, style.FontSizeBase * 1.25f);
    widgets::Text("Play on iPad");
    ImGui::PopFont();
    widgets::Text("%s", ("This Mac builds the game for your iPad or iPhone, signs it with your own Apple ID, and installs it over the "
                         "cable with a copy of your " + kit.input_noun + ". Your game files stay on your devices.").c_str());
    ImGui::Spacing();
    if (!c.done) {
        widgets::Text("Checking Xcode, your Apple ID and your devices...");
    } else {
        draw_checks(kit, c, team, device, settled);
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    const bool working = this->working();
    if (working) {
        draw_progress(kit);
    } else if (!result.empty()) {
        widgets::TextColored(failed ? kWarning : kGood, "%s", result.c_str());
    }
    // Until when it works (a free team's 7-day profile).
    if (!working && install && install->expires > 0) {
        const bool gone = install->expires <= unix_now();
        const std::string where = install->device_name.empty() ? std::string("your iPad") : install->device_name;
        if (gone && !install->short_lived) {
            widgets::TextColored(kWarning, "The game on %s stopped opening on %s. Reinstall it (your saves stay).", where.c_str(), show_time(install->expires).c_str());
        } else if (install->short_lived) {
            const std::string text = gone ? "The game on " + where + " stopped opening on " + show_time(install->expires) +
                                                ": a free Apple ID's apps work for 7 days. Reinstall it (your saves stay)."
                                          : "Works on " + where + " until " + show_time(install->expires) +
                                                " (a free Apple ID's apps work for 7 days; then reinstall it: your saves stay).";
            widgets::TextColored(gone ? kWarning : kQuiet, "%s", text.c_str());
        } else {
            widgets::TextColored(kQuiet, "Works on %s until %s.", where.c_str(), show_time(install->expires).c_str());
        }
    }
    // Built without the entitlements its app asked for (shown again after the build's own message is gone).
    if (!working && install && !install->without.empty() && result.empty())
        widgets::TextColored(kQuiet, "Installed without %s, which Xcode couldn't sign with that team.", install->without.c_str());
    if (!working && !failed && result.starts_with("The game is installed"))
        widgets::TextColored(kQuiet, "The first time: on the device, Settings > General > VPN & Device Management, tap your Apple ID and Trust it.");
    ImGui::Spacing();

    ImGui::BeginDisabled(!settled);
    ImGui::BeginDisabled(!all_ready || !idle);
    if (widgets::Button(install ? "Build again and install" : "Build and install")) run(kit, Task::Building);
    // Renew the signature, reusing the compiled game when its inputs match.
    std::error_code ec;
    if (install && fs::is_regular_file(lifted_archive(kit), ec)) {
        beside("Reinstall on iPad");
        if (widgets::Button("Reinstall on iPad")) run(kit, Task::Reinstalling);
    }
    ImGui::EndDisabled();
    beside("Check again");
    if (widgets::Button("Check again")) {
        check_due_ = true;
        if (task_ == Task::Devices) cancel_ = true;  // (that check looks for them too)
    }
    if (details) {
        beside("Show build.log");
        if (widgets::Button("Show build.log"))
            if (const auto opened = open_with_system(ios_log(kit)); !opened) {
                const std::lock_guard lock(mutex_);
                if (result_.find("build.log can't be opened") == std::string::npos) result_ += " (build.log can't be opened: " + opened.error() + ".)";
            }
    }
    ImGui::EndDisabled();
    beside("Back");
    // (During a check too: one runs every few seconds while a device is missing, and a tool may never answer.)
    ImGui::BeginDisabled(working);
    if (widgets::Button("Back")) {
        open_ = false;
        if (task_ != Task::None) cancel_ = true;
    }
    ImGui::EndDisabled();
    if (!all_ready && c.done && !working) widgets::TextColored(kQuiet, "Each step above needs to be ready first.");
    return true;
}

}  // namespace qilin::launcher
