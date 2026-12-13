// Builds a Deki game as an external Tactility app instead of as firmware.
//
// Lives in this package's editor/ folder, so it is compiled into the package's
// editor-side DLL and registered when a project has the package installed (as
// deki-esp32-integration ships the ESP-IDF backend), and never into an app
// build, which leaves editor/ out. The editor knows nothing about Tactility.
//
// What Tactility wants, and why this does not look like the ESP-IDF builder:
//   - the artifact is an app loaded at runtime, not a firmware image: a
//     relocatable ELF on a device, a shared object in the simulator
//   - the app is built by Tactility's own tool, the SDK's app.py, against a
//     TactilitySDK, through a root CMakeLists that calls tactility_project_*
//   - there is no flashing: an app is installed over the network (the
//     simulator's development service, a device's over Wi-Fi), from an SD
//     card, or through the on-device App Hub
//
// A platform names what it runs on with one framework option:
//   idfTarget          a chip, "esp32s3" or "esp32p4" - a device app
//   tactilityPlatform  "linux-x86_64" - the Tactility simulator, on Linux
//
// The simulator compiles the game into the shared object the simulator loads
// (GenerateSimulatorComponent); a device compiles it as the ESP-IDF component
// elf_loader links into the relocatable ELF (GenerateDeviceComponent).

#include <deki-editor/build/BuilderPlugin.h>
#include <deki-editor/build/BuilderDefinition.h>
#include <deki-editor/build/CMakeGenUtils.h>
#include <deki-editor/build/FirmwareBuilderBase.h>
#include <deki-editor/build/PlatformConfig.h>
#include <deki-editor/build/ProjectPaths.h>
#include <deki-editor/build/TargetBuilder.h>
#include <deki-editor/EditorPaths.h>
#include <deki-editor/EditorSettings.h>
#include <deki-editor/FeatureResolver.h>
#include <deki-editor/Localization.h>
#include <deki-editor/Paths.h>
#include <deki-editor/ShellCommand.h>
#include <deki/LogSystem.h>
#include <nlohmann/json.hpp>

#include "TactilityToolchain.h"
#include "ElfImports.h"
#include "TactilityToolchainDefinition.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

// Named, not `using namespace`: the package build compiles several sources as
// one translation unit, and a file-scope using-directive would leak into the
// runtime sources batched after this one.
namespace DekiEditor
{
namespace
{

/// Chips whose silicon can execute a relocated ELF out of PSRAM.
///
/// Espressif's elf_loader can map PSRAM onto the instruction bus only on these
/// two. On the classic ESP32 and the C6 an app's code must live in internal
/// RAM, and an engine does not fit there (Tactility and small apps do). Refusing
/// here beats a -ENOMEM at load time on the device.
const std::vector<std::string>& ExecutableFromPsramTargets()
{
    static const std::vector<std::string> kTargets = { "esp32s3", "esp32p4" };
    return kTargets;
}

/// The simulator platform this machine can build and run, or empty when it
/// cannot run the simulator at all. Tactility names it by architecture.
std::string HostSimulatorPlatform()
{
#if defined(__linux__) && defined(__x86_64__)
    return "linux-x86_64";
#else
    return "";
#endif
}

std::string Join(const std::vector<std::string>& v, const char* sep)
{
    std::string out;
    for (const auto& s : v)
    {
        out += (out.empty() ? "" : sep) + s;
    }
    return out;
}

std::string ToCMakePath(std::string p)
{
    std::replace(p.begin(), p.end(), '\\', '/');
    return p;
}

/// The TactilitySDK platform a platform config builds for: its chip, or its
/// simulator platform.
std::string SdkPlatformOf(const PlatformConfig& config)
{
    const std::string chip = config.Option("idfTarget");
    return chip.empty() ? config.Option("tactilityPlatform") : chip;
}

bool IsAlnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

// Tactility's own manifest rules (app-module manifest.cpp and
// package_manifest_parsing.cpp at the pinned commit). An app that breaks one
// builds and packages fine and is then refused at install, so they are
// checked here. The fields are copied into 32-byte buffers with a terminator,
// hence 31.

/// app.0.id, and the binary name (app.0.binary is the same string): letters,
/// digits and '.', 5 to 31 characters. It also reaches a C string literal and
/// a CMake target name, which both accept those.
bool IsValidAppId(const std::string& id)
{
    if (id.size() < 5 || id.size() > 31)
    {
        return false;
    }
    return std::all_of(id.begin(), id.end(), [](char c) { return IsAlnum(c) || c == '.'; });
}

/// app.0.name: letters, digits, space and '-', 2 to 31 characters.
bool IsValidAppName(const std::string& name)
{
    if (name.size() < 2 || name.size() > 31)
    {
        return false;
    }
    return std::all_of(name.begin(), name.end(), [](char c) { return IsAlnum(c) || c == ' ' || c == '-'; });
}

/// version.name: letters, digits, '.', '-' and '_', at most 16 characters.
bool IsValidVersionName(const std::string& version)
{
    if (version.empty() || version.size() > 16)
    {
        return false;
    }
    return std::all_of(version.begin(), version.end(),
                       [](char c) { return IsAlnum(c) || c == '.' || c == '-' || c == '_'; });
}

/// The name the launcher shows: the platform's appName, else the project's own
/// name from deki.json.
std::string AppNameFor(const std::string& projectPath, const PlatformConfig& config)
{
    const std::string explicitName = config.Option("appName");
    if (!explicitName.empty())
    {
        return explicitName;
    }
    std::ifstream in(fs::path(projectPath) / "deki.json");
    const nlohmann::json j = nlohmann::json::parse(in, nullptr, /*allow_exceptions=*/false);
    return j.is_object() ? j.value("name", std::string()) : std::string();
}

/// True for a need named as the store's device list names what a board has:
/// lowercase letters, digits and '-', at most 32.
bool IsNeedName(const std::string& name)
{
    return !name.empty() && name.size() <= 32 &&
           std::all_of(name.begin(), name.end(),
                       [](char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'; });
}

/// What a device must have for the packages a build compiles, into `out`:
/// each package names it in its package.json ("deviceNeeds": ["gps"]), by
/// the names the store's device list gives what a board has. Sorted, each
/// once. False, with the reason logged, for a need that is not such a name:
/// dropping it would offer the app to devices without it.
bool DeviceNeedsOf(const std::string& projectPath, const std::vector<CMakeGen::PackageEntry>& packages,
                   const std::set<std::string>& activeIds, std::vector<std::string>& out)
{
    std::set<std::string> needs;
    for (const auto& pkg : packages)
    {
        if (!activeIds.count(pkg.id) && !activeIds.count(pkg.dirName))
        {
            continue;
        }
        std::ifstream in(fs::path(projectPath) / "packages" / pkg.dirName / "package.json");
        const nlohmann::json manifest = nlohmann::json::parse(in, nullptr, false);
        if (manifest.is_discarded() || !manifest.contains("deviceNeeds") || !manifest["deviceNeeds"].is_array())
        {
            continue;
        }
        for (const auto& need : manifest["deviceNeeds"])
        {
            if (!need.is_string() || !IsNeedName(need.get<std::string>()))
            {
                DEKI_LOG_ERROR("Tactility backend: package '%s' names a device need that is not lowercase letters, "
                               "digits and '-': %s",
                               pkg.id.c_str(), need.dump().c_str());
                return false;
            }
            needs.insert(need.get<std::string>());
        }
    }
    out.assign(needs.begin(), needs.end());
    return true;
}

/// Writes deki-app.json into the app's assets, which the .app carries: what
/// the Deki store reads to know the app without asking the developer. Its
/// id, name and version, the system it is built for, what a device must have
/// for it, and the smallest screen it is laid out for. The store's upload
/// page reads it to fill its form.
bool WriteStoreDescription(const fs::path& assets, const PlatformConfig& config, const std::string& appName,
                           const std::vector<std::string>& needs)
{
    nlohmann::json description;
    description["format"] = 1;
    description["id"] = config.Option("appId");
    description["name"] = appName;
    description["version"] = config.Option("appVersion", "0.1.0");
    const std::string code = config.Option("appVersionCode", "1");
    description["versionCode"] = std::all_of(code.begin(), code.end(), [](char c) { return c >= '0' && c <= '9'; }) &&
                                         !code.empty() && code.size() <= 9
                                     ? std::stoi(code)
                                     : 0;
    description["target"] = "tactility-" + SdkPlatformOf(config);
    description["system"] = { { "name", "tactility" }, { "sdk", config.Option("targetSdk", TactilityPin::kVersion) } };
    description["needs"] = needs;
    if (config.screenWidth > 0 && config.screenHeight > 0)
    {
        description["minScreen"] = std::to_string(config.screenWidth) + "x" + std::to_string(config.screenHeight);
    }
    std::error_code ec;
    fs::create_directories(assets, ec);
    std::ofstream out(assets / "deki-app.json", std::ios::binary);
    // A name that is not UTF-8 is written with U+FFFD where it breaks, not thrown.
    out << description.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) << "\n";
    return static_cast<bool>(out);
}

class TactilityBuilder : public FirmwareBuilderBase
{
public:
    TactilityBuilder()
    {
        BuilderDefinition def;
        std::string error;
        if (ParseBuilderDefinition(kTactilityToolchainDefinition, def, error))
        {
            m_ToolchainMgr.Initialize(def);
        }
        else
        {
            DEKI_LOG_ERROR("Tactility backend: its own toolchain definition does not parse (%s)", error.c_str());
        }
    }

    ~TactilityBuilder() override
    {
        m_CancelRequested = true;
        m_SdkCancel = true;
        if (m_BuildThread.joinable())
        {
            m_BuildThread.join();
        }
        if (m_SdkThread.joinable())
        {
            m_SdkThread.join();
        }
    }

    const char* GetName() const override { return "Tactility App"; }
    std::string GetFrameworkId() const override { return "tactility"; }
    // The deepest seen: ESP-IDF's mbedtls, under build/cmake-build-<chip>/esp-idf/mbedtls/...
    size_t LongestBuildPath(const std::string& projectPath) const override { return projectPath.size() + 236; }
    const char* GetDescription() const override
    {
        return TrMark("Build as a loadable app for a device running Tactility, or for its simulator");
    }

    std::vector<std::string> ValidatePlatform(const PlatformConfig& config) const override
    {
        std::vector<std::string> problems;

        const std::string chip = config.Option("idfTarget");
        const std::string sim = config.Option("tactilityPlatform");
        if (!chip.empty() && !sim.empty())
        {
            problems.push_back("set idfTarget (a device) or tactilityPlatform (the simulator), not both");
        }
        else if (chip.empty() && sim.empty())
        {
            problems.push_back("name what the app runs on: idfTarget for a device chip, or tactilityPlatform "
                               "for the simulator (linux-x86_64)");
        }
        else if (!sim.empty())
        {
            const std::string host = HostSimulatorPlatform();
            if (!TactilitySdk::IsPosix(sim))
            {
                problems.push_back("tactilityPlatform '" + sim +
                                   "' is not a simulator platform (<os>-<architecture>, such as linux-x86_64)");
            }
            else if (host.empty())
            {
                problems.push_back("the Tactility simulator runs on x86-64 Linux only; build this platform with "
                                   "the editor on Linux (WSL works)");
            }
            else if (sim != host)
            {
                problems.push_back("tactilityPlatform '" + sim + "' does not match this machine, which runs " + host);
            }
        }
        else
        {
            const auto& ok = ExecutableFromPsramTargets();
            if (std::find(ok.begin(), ok.end(), chip) == ok.end())
            {
                problems.push_back("idfTarget '" + chip +
                                   "' cannot run a Deki app: an external app's code is relocated into RAM at "
                                   "load, and only " +
                                   Join(ok, " and ") +
                                   " can execute it from PSRAM. Tactility supports other chips, but an engine "
                                   "does not fit in their internal RAM.");
            }
        }

        const std::string appId = config.Option("appId");
        if (appId.empty())
        {
            problems.push_back("appId is not set; Tactility keys an app's assets and user data "
                               "off it (e.g. 'com.example.mygame')");
        }
        else if (!IsValidAppId(appId))
        {
            problems.push_back("appId '" + appId + "' is not a Tactility app id: 5 to 31 letters, digits and '.'");
        }

        const std::string appName = config.Option("appName");
        if (!appName.empty() && !IsValidAppName(appName))
        {
            problems.push_back("appName '" + appName +
                               "' is not a Tactility app name: 2 to 31 letters, digits, spaces and '-'");
        }

        const std::string version = config.Option("appVersion", "0.1.0");
        if (!IsValidVersionName(version))
        {
            problems.push_back("appVersion '" + version +
                               "' is not a Tactility version name: up to 16 letters, digits, '.', '-' and '_'");
        }

        return problems;
    }

    // ---- deploy: over the development service --------------------------------
    //
    // Installs the app without starting it: it appears in the OS's Apps menu
    // like any other and is opened from there. Both the simulator and a
    // device install through tools/tt.py, which finds a device on the network
    // itself, since Tactility does not advertise it. A device must be on Wi-Fi
    // with Settings > Development on.
    //
    // A device has no target to list unless the platform names one
    // (frameworkOptions.deviceHost); with none, tt.py installs on the first
    // device it finds. --deploy-target <address> aims at another.

    bool SupportsDeploy() const override { return m_HasPlatformConfig; }
    const char* GetDeployLabel() const override { return "Install"; }

    std::vector<DeployTarget> EnumerateDeployTargets() const override
    {
        if (IsSimulator())
        {
            return { DeployTarget{ "localhost", "Tactility simulator on this machine" } };
        }
        // A device on USB, as a drive: Settings > USB > mass storage (SD card)
        // restarts it as one. tt.py unpacks the app onto the card.
        std::vector<DeployTarget> targets;
        for (const std::string& drive : TactilityDrives())
        {
            targets.push_back({ "usb:" + drive, "Tactility SD card on USB (" + drive + ")" });
        }
        const std::string host = m_PlatformConfig.Option("deviceHost");
        if (!host.empty())
        {
            targets.push_back({ host, "Tactility device at " + host + " (Wi-Fi)" });
        }
        return targets;
    }

    // Mounted drives holding a Tactility SD card: tactility/ at the root, the
    // data folder installed apps live in. What tt.py's usb_drives() finds.
    static std::vector<std::string> TactilityDrives()
    {
        std::vector<std::string> drives;
        std::error_code ec;
#ifdef _WIN32
        for (char letter = 'C'; letter <= 'Z'; ++letter)
        {
            const std::string root = std::string(1, letter) + ":\\";
            if (fs::is_directory(fs::path(root) / "tactility", ec))
            {
                drives.push_back(std::string(1, letter) + ":");
            }
        }
#else
        for (const char* parent : { "/Volumes", "/media", "/run/media", "/mnt" })
        {
            for (const auto& entry : fs::directory_iterator(parent, ec))
            {
                // /media/<user>/<volume> and /run/media/<user>/<volume> too
                if (fs::is_directory(entry.path() / "tactility", ec))
                {
                    drives.push_back(entry.path().string());
                    continue;
                }
                for (const auto& inner : fs::directory_iterator(entry.path(), ec))
                {
                    if (fs::is_directory(inner.path() / "tactility", ec))
                    {
                        drives.push_back(inner.path().string());
                    }
                }
            }
        }
#endif
        return drives;
    }

    void Deploy(const std::string& projectPath, const std::string& deployTargetId, BuildOutputCallback out,
                BuildProgressCallback progress) override
    {
        const std::string host = !deployTargetId.empty() ? deployTargetId
                                 : IsSimulator()         ? std::string("localhost")
                                                         : m_PlatformConfig.Option("deviceHost");
        RunOnBuildThread([this, projectPath, host, out, progress]() { DoDeploy(projectPath, host, out, progress); });
    }

    // ---- build files -------------------------------------------------------

    std::string GetBuildDirectory(const std::string& projectPath) const override
    {
        // Per platform: two Tactility platforms in one project must not share
        // a build tree (a device ELF and a simulator .so, or two chips).
        const std::string id = m_PlatformConfig.id.empty() ? std::string("tactility") : m_PlatformConfig.id;
        return (ProjectPaths::Build(projectPath) / id).string();
    }

    // The app's assets directory, which app.py packs into the .app: the
    // boot payload (project_data.bin, boot.scene) lands at its root, which the
    // app reads as F:/.
    std::string GetBootPayloadDirectory(const std::string& projectPath) const override
    {
        return GetBuildDirectory(projectPath) + "/assets";
    }

    bool GenerateBuildFiles(const std::string& projectPath, const PlatformConfig& config,
                            const std::vector<std::string>& packageDefines) override
    {
        const fs::path root = fs::path(GetBuildDirectory(projectPath));
        std::error_code ec;
        fs::create_directories(root / "main", ec);

        const std::string appId = config.Option("appId");
        const std::string appName = AppNameFor(projectPath, config);
        if (!IsValidAppName(appName))
        {
            // Tactility would refuse the app at install, after a full build.
            DEKI_LOG_ERROR("Tactility backend: the app name '%s' (the project's name; set appName on the "
                           "platform to choose another) is not a Tactility app name: 2 to 31 letters, "
                           "digits, spaces and '-'",
                           appName.c_str());
            return false;
        }
        const std::string platform = SdkPlatformOf(config);
        const bool posix = TactilitySdk::IsPosix(platform);

        // A device app links with this package's script, which keeps the
        // static constructor tables inside the sections elf_loader loads
        // (link/tactility-app-xtensa.ld), written for Xtensa, and its version
        // script, which exports nothing (link/tactility-app.map).
        std::string linkScript;
        std::string versionScript;
        if (!posix)
        {
            if (platform != "esp32s3")
            {
                DEKI_LOG_ERROR("Tactility backend: device apps for %s need a link script for its architecture, "
                               "which this package does not have yet; only esp32s3 builds",
                               platform.c_str());
                return false;
            }
            for (const auto& pkg : CMakeGen::ScanPackageManifests(projectPath))
            {
                if (pkg.id == "deki-tactility-integration")
                {
                    const fs::path link = fs::path(projectPath) / "packages" / pkg.dirName / "link";
                    linkScript = ToCMakePath((link / "tactility-app-xtensa.ld").string());
                    versionScript = ToCMakePath((link / "tactility-app.map").string());
                }
            }
            std::error_code exists;
            if (linkScript.empty() || !fs::is_regular_file(linkScript, exists) ||
                !fs::is_regular_file(versionScript, exists))
            {
                DEKI_LOG_ERROR("Tactility backend: the app link scripts are missing from the "
                               "deki-tactility-integration package (link/tactility-app-xtensa.ld, "
                               "link/tactility-app.map)");
                return false;
            }
        }

        // app.py reads this to build and package the app. One app, built
        // at the project root (a v3 manifest with a single app.0 block).
        {
            std::ofstream f(root / "manifest.properties");
            f << "manifest.version=0.3\n"
              << "target.sdk=" << config.Option("targetSdk", TactilityPin::kVersion) << "\n"
              << "target.platforms=" << platform << "\n"
              << "id=" << appId << "\n"
              << "version.name=" << config.Option("appVersion", "0.1.0") << "\n"
              << "version.code=" << config.Option("appVersionCode", "1") << "\n"
              << "app.0.id=" << appId << "\n"
              << "app.0.name=" << appName << "\n"
              << "app.0.binary=" << appId << "\n";
        }

        // app.py's own template: it rewrites any root CMakeLists whose
        // first line is not its current version marker, and keeps one that
        // has it. A device app adds its link script, which elf_loader's
        // project_elf() puts on the link line from ELF_LIBS.
        {
            std::ofstream f(root / "CMakeLists.txt");
            f << "# tactility-cmakelists-version: 1\n"
              << "cmake_minimum_required(VERSION 3.20)\n"
              << "\n"
              << "if (NOT DEFINED ENV{TACTILITY_SDK_PATH})\n"
              << "    message(FATAL_ERROR \"TACTILITY_SDK_PATH environment variable is not set\")\n"
              << "endif()\n"
              << "\n"
              << "get_filename_component(TACTILITY_SDK_PATH \"$ENV{TACTILITY_SDK_PATH}\" ABSOLUTE)\n"
              << "include(\"${TACTILITY_SDK_PATH}/TactilitySDK.cmake\")\n"
              << "\n";
            if (!linkScript.empty())
            {
                f << "set(ELF_LIBS \"-Wl,-T," << linkScript << "\" \"-Wl,--version-script=" << versionScript
                  << "\")\n\n";
            }
            f << "tactility_project_pre(" << appId << ")\n"
              << "project(" << appId << ")\n"
              << "tactility_project_post(" << appId << ")\n";
        }

        if (posix)
        {
            return GenerateSimulatorComponent(projectPath, root, config, packageDefines);
        }

        return GenerateDeviceComponent(projectPath, root, config, packageDefines);
    }

    // ---- build -------------------------------------------------------------

    void Build(const std::string& projectPath, BuildOutputCallback out, BuildProgressCallback progress) override
    {
        RunOnBuildThread([this, projectPath, out, progress]() { DoBuild(projectPath, out, progress); });
    }

    void Clean(const std::string& projectPath, BuildOutputCallback, BuildProgressCallback) override
    {
        std::error_code ec;
        fs::remove_all(GetBuildDirectory(projectPath), ec);
    }

    std::string GetPlatformKey() const override { return "tactility"; }

    // ---- toolchain ---------------------------------------------------------
    //
    // A device app: ESP-IDF 6.1 (shared with the ESP32 package) and the
    // TactilitySDK for its chip. The simulator: only its TactilitySDK, which
    // is the simulator's own build packaged; it needs no ESP-IDF.

    bool IsToolchainInstalled() const override
    {
        const std::string platform = Platform();
        if (platform.empty())
        {
            return false;
        }
        if (TactilitySdk::IsPosix(platform))
        {
            return TactilitySdk::IsBuilt(platform);
        }
        return IdfReady() && TactilitySdk::IsBuilt(platform);
    }

    std::string GetToolchainStatus() const override
    {
        const std::string platform = Platform();
        if (platform.empty())
        {
            return "The platform names no Tactility target (idfTarget or tactilityPlatform)";
        }
        const bool posix = TactilitySdk::IsPosix(platform);
        if (!posix && !IdfReady())
        {
            return "ESP-IDF 6.1 is not installed; install the ESP-IDF SDK component";
        }
        if (!TactilitySdk::IsBuilt(platform))
        {
            return "The TactilitySDK " + std::string(TactilityPin::kVersion) + " for " + platform +
                   " has not been built; install the TactilitySDK component";
        }
        return (posix ? std::string() : std::string("ESP-IDF 6.1 and ")) + "TactilitySDK " + TactilityPin::kVersion +
               " for " + platform + " " + (posix ? "is" : "are") + " installed";
    }

    std::vector<ToolchainComponent> GetToolchainComponents() const override
    {
        const std::string platform = Platform();
        std::vector<ToolchainComponent> components;
        if (!TactilitySdk::IsPosix(platform))
        {
            components = m_ToolchainMgr.GetComponents();
        }

        ToolchainComponent sdk;
        sdk.id = "tactility-sdk";
        sdk.displayName = "TactilitySDK (" + platform + ")";
        sdk.canInstall = true;
        sdk.canSetup = false;
        sdk.latestVersion =
            std::string(TactilityPin::kVersion) + " @ " + std::string(TactilityPin::kCommit).substr(0, 12);
        if (m_SdkBusy)
        {
            sdk.status = ToolchainComponentStatus::Installing;
        }
        else if (TactilitySdk::IsBuilt(platform))
        {
            sdk.status = ToolchainComponentStatus::Installed;
            sdk.installedVersion = sdk.latestVersion;
        }
        else
        {
            sdk.status = ToolchainComponentStatus::NotInstalled;
        }
        sdk.tooltip = TactilitySdk::IsPosix(platform)
                          ? TrMark("The Tactility simulator, built from Tactility's sources at the pinned commit and "
                                   "packaged as an SDK with its app build tool. Takes a while.")
                          : TrMark("Built from Tactility's sources at the pinned commit (0.8 has no published SDK "
                                   "yet) and packaged with its app build tool. Needs the ESP-IDF SDK first; takes a "
                                   "while.");
        components.push_back(sdk);
        return components;
    }

    void InstallToolchainComponent(const std::string& componentId, BuildProgressCallback cb) override
    {
        if (componentId != "tactility-sdk")
        {
            m_ToolchainMgr.InstallComponent(componentId, cb);
            return;
        }

        auto fail = [&cb](const std::string& error)
        {
            if (cb)
            {
                BuildProgress p;
                p.state = BuildState::Failed;
                p.error = error;
                cb(p);
            }
        };
        const std::string platform = Platform();
        if (platform.empty())
        {
            return fail("The platform names no Tactility target (idfTarget or tactilityPlatform)");
        }
        if (m_SdkBusy)
        {
            return fail("The TactilitySDK is already being built");
        }
        if (!TactilitySdk::IsPosix(platform) && !IdfReady())
        {
            return fail("Install the ESP-IDF SDK component first: the TactilitySDK is built with it");
        }

        if (m_SdkThread.joinable())
        {
            m_SdkThread.join();
        }
        m_SdkBusy = true;
        m_SdkCancel = false;
        const std::string idfPath = IdfPath();
        m_SdkThread = std::thread(
            [this, platform, idfPath, cb]()
            {
                auto line = [&cb](const std::string& text)
                {
                    if (cb)
                    {
                        BuildProgress p;
                        p.state = BuildState::Building;
                        p.statusText = text;
                        cb(p);
                    }
                };
                const std::string error = TactilitySdk::Build(platform, idfPath, line, &m_SdkCancel);
                if (cb)
                {
                    BuildProgress p;
                    p.state = error.empty() ? BuildState::Completed : BuildState::Failed;
                    p.statusText = error.empty() ? "TactilitySDK built" : "";
                    p.error = error;
                    p.progress = 1.0f;
                    cb(p);
                }
                m_SdkBusy = false;
            });
    }

    void SetupToolchainComponent(const std::string& componentId, BuildProgressCallback cb) override
    {
        m_ToolchainMgr.SetupComponent(componentId, cb);
    }

    bool IsToolchainBusy() const override { return m_ToolchainMgr.IsBusy() || m_SdkBusy; }

private:
    /// The SDK platform of the bound platform. Before any platform is bound
    /// (a toolchain listing with none selected) it describes the default
    /// device chip.
    std::string Platform() const
    {
        if (!m_HasPlatformConfig)
        {
            return "esp32s3";
        }
        return SdkPlatformOf(m_PlatformConfig);
    }

    bool IsSimulator() const { return m_HasPlatformConfig && TactilitySdk::IsPosix(Platform()); }

    std::string IdfPath() const { return EditorPaths::GetToolchainsDir() + "/espressif/esp-idf"; }

    // Installed and at the pinned version: the manager reports a different
    // version as UpdateAvailable, which is not good enough to build with.
    bool IdfReady() const
    {
        for (const auto& c : m_ToolchainMgr.GetComponents())
        {
            if (c.id == "esp-idf")
            {
                return c.status == ToolchainComponentStatus::Installed;
            }
        }
        return false;
    }

    // The simulator app: everything the game is made of - engine, packages,
    // game sources, reflection - compiled into the shared object app.py
    // builds. tactility_project_post() adds this directory; the SDK's
    // tactility_component_register() makes the .so and links the SDK's
    // headers-only target, since the simulator resolves Tactility's own
    // symbols when it loads the app.
    bool GenerateSimulatorComponent(const std::string& projectPath, const fs::path& root, const PlatformConfig& config,
                                    const std::vector<std::string>& packageDefines)
    {
        const std::string enginePath = ToCMakePath(EditorSettings::GetEnginePath());
        if (enginePath.empty())
        {
            DEKI_LOG_ERROR("Tactility backend: the editor cannot find its engine sources");
            return false;
        }

        const auto allPackages = CMakeGen::ScanPackageManifests(projectPath);
        const auto activeIds = CMakeGen::ResolveActivePackages(allPackages, packageDefines, config.Capabilities());
        std::string transformWhy;
        const CMakeGen::TransformWidth transformWidth =
            CMakeGen::ResolveProjectTransformWidth(allPackages, CMakeGen::ReadProjectTags(projectPath), &transformWhy);
        const std::vector<std::string> transformDefines = CMakeGen::TransformDefines(transformWidth);

        const StripPlan strip = ComputeStripPlan(projectPath, config.id);
        // A CMake list, tested one pattern at a time: joined with "|", more
        // than ten left-out components failed to configure ("Too many
        // parentheses"); a CMake regular expression takes at most ten groups.
        // One quoted argument each: escaped, a ';' would not separate them.
        std::string stripSourceRegexes;
        for (const auto& rx : strip.SourceExcludeRegexes())
        {
            stripSourceRegexes += " \"" + CMakeGen::EscapeCMakeString(rx) + "\"";
        }

        // Everything the game's code is compiled with, and generated under.
        // The engine is told its target the way every backend tells it: the
        // screen, the colour format, no IRAM placement to ask for
        // (DEKI_FAST_ATTR empty, below).
        std::vector<std::string> defines = { "DEKI_TACTILITY_TARGET" };
        for (const auto& d : transformDefines)
        {
            defines.push_back(d);
        }
        for (const auto& d : config.defines)
        {
            defines.push_back(d);
        }
        for (const auto& d : packageDefines)
        {
            defines.push_back(d);
        }
        if (m_BuildOptions.enableLogging)
        {
            defines.push_back("DEKI_LOG_ENABLED");
        }
        if (m_BuildOptions.enableInternalLogging)
        {
            defines.push_back("DEKI_LOG_INTERNAL_ENABLED");
        }

        std::ostringstream f;
        f << "# Generated by the Deki Tactility builder. Do not edit.\n"
          << "# " << config.displayName << ": the game as a shared object the Tactility simulator loads.\n\n";

        f << "set(CMAKE_CXX_STANDARD 23)\n"
          << "set(CMAKE_CXX_STANDARD_REQUIRED ON)\n"
          // Everything ends up inside a shared object, the engine's static
          // library included.
          << "set(CMAKE_POSITION_INDEPENDENT_CODE ON)\n"
          // Every launch must start fresh, as on a device, where the loader
          // relocates a new copy each time. GCC marks template statics and
          // inline variables STB_GNU_UNIQUE, and glibc never unloads a library
          // that has one, so after the simulator's dlclose() the next launch
          // would run on the last one's state (memory counters, singletons)
          // and crash. Applies to everything compiled into the app, the
          // engine included.
          << "add_compile_options(-fno-gnu-unique)\n\n";

        // Absolute, and rewritten on every build: app.py runs the
        // configure itself, so nothing can be passed on its command line.
        f << "set(DEKI_PROJECT_ROOT \"" << ToCMakePath(projectPath) << "\")\n"
          << "set(DEKI_ENGINE_PATH \"" << enginePath << "\")\n\n";

        f << "set(DEKI_TRANSFORM_2D " << (transformWidth != CMakeGen::TransformWidth::None ? "ON" : "OFF")
          << " CACHE BOOL \"\" FORCE)\n"
          << "set(DEKI_TRANSFORM_3D " << (transformWidth == CMakeGen::TransformWidth::ThreeD ? "ON" : "OFF")
          << " CACHE BOOL \"\" FORCE)\n"
          << "message(STATUS \"Deki transform: " << CMakeGen::EscapeCMakeString(transformWhy) << "\")\n"
          << "add_subdirectory(\"${DEKI_ENGINE_PATH}\" \"${CMAKE_BINARY_DIR}/deki-engine\")\n\n";

        f << "target_compile_definitions(deki-engine-core PUBLIC\n"
          << "    DEKI_TACTILITY_TARGET\n"
          << "    \"DEKI_SCREEN_WIDTH=" << config.screenWidth << "\"\n"
          << "    \"DEKI_SCREEN_HEIGHT=" << config.screenHeight << "\"\n"
          << "    \"DEKI_ENABLE_TRANSPARENCY=true\"\n"
          << "    \"DEKI_FAST_ATTR=\"";
        if (m_BuildOptions.enableLogging)
        {
            f << "\n    DEKI_LOG_ENABLED";
        }
        f << ")\n\n";

        // The game's own sources. PluginExports.cpp is the editor DLL's glue.
        CMakeGen::EmitProjectSourceCollection(f, "${DEKI_PROJECT_ROOT}/src");
        f << "list(FILTER PROJECT_SOURCES EXCLUDE REGEX \"PluginExports\\\\.cpp$\")\n\n";

        // Packages: the same collection as the desktop build's. Each
        // package's entry is its editor-plugin glue and stays out; the app's
        // entry point is an ordinary source of this package (TactilityApp.cpp).
        // editor/, tests/ and the checked-in generated/ stay out too; the
        // reflection for this configuration is generated below.
        f << "set(_ALL_PACKAGE_SOURCES \"\")\n"
          << "set(PACKAGE_INCLUDE_DIRS \"\")\n"
          << "set(PACKAGE_DEFINES \"\")\n"
          << "set(_ALL_SYSTEM_LIBS \"\")\n"
          << "set(_RC_PKG_DIRS \"\")\n"
          << "set(_RC_PKG_TAGS \"\")\n"
          << "set(_RC_PKG_PREFIXES \"\")\n"
          << "set(_RC_PKG_OUTDIRS \"\")\n"
          << "message(STATUS \"Deki stripping: " << CMakeGen::EscapeCMakeString(strip.summary) << "\")\n"
          << "set(_DEKI_STRIP_SRC_REGEXES" << stripSourceRegexes << ")\n";

        f << "set(_DEKI_ACTIVE_PACKAGES";
        for (const auto& id : activeIds)
        {
            f << " \"" << CMakeGen::EscapeCMakeString(id) << "\"";
        }
        f << ")\n";

        f << "file(GLOB PACKAGE_CMAKE_FILES CONFIGURE_DEPENDS \"${DEKI_PROJECT_ROOT}/packages/*/package.cmake\")\n"
          << "foreach(PACKAGE_CMAKE ${PACKAGE_CMAKE_FILES})\n"
          << "    get_filename_component(PACKAGE_DIR \"${PACKAGE_CMAKE}\" DIRECTORY)\n"
          << "    get_filename_component(_MOD_NAME \"${PACKAGE_DIR}\" NAME)\n"
          // A package this platform cannot have (the desktop's SDL3, say)
          // is not compiled at all.
          << "    if(NOT _MOD_NAME IN_LIST _DEKI_ACTIVE_PACKAGES)\n"
          << "        continue()\n"
          << "    endif()\n"
          << "    unset(PACKAGE_ENTRY)\n"
          << "    unset(PACKAGE_UPPER)\n"
          << "    unset(PACKAGE_PREFIX)\n"
          << "    unset(PACKAGE_SYSTEM_LIBS)\n"
          << "    include(\"${PACKAGE_CMAKE}\")\n"
          << "    if(PACKAGE_UPPER)\n"
          << "        list(APPEND PACKAGE_DEFINES \"DEKI_${PACKAGE_UPPER}_EXPORTS\")\n"
          << "    endif()\n"
          << "    if(PACKAGE_SYSTEM_LIBS)\n"
          << "        list(APPEND _ALL_SYSTEM_LIBS ${PACKAGE_SYSTEM_LIBS})\n"
          << "    endif()\n"
          << "    set(_ENTRY_PATH \"\")\n"
          << "    if(PACKAGE_ENTRY)\n"
          << "        set(_ENTRY_PATH \"${PACKAGE_DIR}/${PACKAGE_ENTRY}\")\n"
          << "    endif()\n"
          << "    file(GLOB_RECURSE _MOD_SRCS CONFIGURE_DEPENDS \"${PACKAGE_DIR}/*.cpp\" \"${PACKAGE_DIR}/*.c\")\n"
          << "    foreach(SRC ${_MOD_SRCS})\n"
          << "        string(FIND \"${SRC}\" \"/editor/\" _IS_EDITOR)\n"
          << "        string(FIND \"${SRC}\" \"/tests/\" _IS_TESTS)\n"
          << "        string(FIND \"${SRC}\" \"/generated/\" _IS_GEN)\n"
          << "        set(_IS_STRIPPED FALSE)\n"
          << "        foreach(_RX IN LISTS _DEKI_STRIP_SRC_REGEXES)\n"
          << "            if(\"${SRC}\" MATCHES \"${_RX}\")\n"
          << "                set(_IS_STRIPPED TRUE)\n"
          << "                break()\n"
          << "            endif()\n"
          << "        endforeach()\n"
          << "        if(_IS_EDITOR EQUAL -1 AND _IS_TESTS EQUAL -1 AND _IS_GEN EQUAL -1 AND NOT _IS_STRIPPED AND NOT "
             "\"${SRC}\" STREQUAL \"${_ENTRY_PATH}\")\n"
          << "            list(APPEND _ALL_PACKAGE_SOURCES \"${SRC}\")\n"
          << "        endif()\n"
          << "    endforeach()\n"
          << "    list(APPEND PACKAGE_INCLUDE_DIRS \"${PACKAGE_DIR}\")\n"
          << "    if(PACKAGE_PREFIX)\n"
          << "        list(APPEND _RC_PKG_DIRS \"${PACKAGE_DIR}\")\n"
          << "        list(APPEND _RC_PKG_TAGS \"${_MOD_NAME}\")\n"
          << "        list(APPEND _RC_PKG_PREFIXES \"${PACKAGE_PREFIX}\")\n"
          << "        list(APPEND _RC_PKG_OUTDIRS \"${CMAKE_BINARY_DIR}/refl/${_MOD_NAME}/generated\")\n"
          << "        list(APPEND PACKAGE_INCLUDE_DIRS \"${CMAKE_BINARY_DIR}/refl/${_MOD_NAME}\")\n"
          << "    endif()\n"
          << "endforeach()\n\n";

        // Reflection for this configuration: it depends on the defines it is
        // generated under, so nothing the editor produced can be reused.
        f << "find_program(DEKI_GXX16 NAMES g++-16 g++)\n"
          << "if(NOT DEKI_GXX16)\n"
          << "    message(FATAL_ERROR \"Deki reflection codegen needs GCC 16.1+\")\n"
          << "endif()\n"
          << "if(_RC_PKG_DIRS)\n"
          << "    include(\"${DEKI_ENGINE_PATH}/cmake/DekiReflectionCodegen.cmake\")\n"
          << "    get_target_property(_TT_SDK_INCS TactilitySDK INTERFACE_INCLUDE_DIRECTORIES)\n"
          << "    deki_reflection_codegen(\n"
          << "        UNIT_PREFIX \"tactility\"\n"
          << "        PACKAGE_DIRS ${_RC_PKG_DIRS}\n"
          << "        PACKAGE_TAGS ${_RC_PKG_TAGS}\n"
          << "        PACKAGE_PREFIXES ${_RC_PKG_PREFIXES}\n"
          << "        PACKAGE_OUTDIRS ${_RC_PKG_OUTDIRS}\n"
          << "        GENERATOR_SRC \"${DEKI_ENGINE_PATH}/tools/reflection_codegen.cpp\" GXX \"${DEKI_GXX16}\"\n"
          << "        INCLUDE_DIRS ${PACKAGE_INCLUDE_DIRS} \"${DEKI_ENGINE_PATH}/include\" "
             "\"${DEKI_ENGINE_PATH}/third_party\" \"${DEKI_PROJECT_ROOT}/packages\" \"${DEKI_PROJECT_ROOT}/src\" "
             "${_TT_SDK_INCS}\n";
        {
            const auto codegenExcludes = strip.CodegenExcludeRegexes();
            if (!codegenExcludes.empty())
            {
                f << "        EXCLUDE_REGEX";
                for (const auto& rx : codegenExcludes)
                {
                    f << " \"" << CMakeGen::EscapeCMakeString(rx) << "\"";
                }
                f << "\n";
            }
        }
        f << "        DEFINES";
        for (const auto& d : defines)
        {
            f << " \"" << CMakeGen::EscapeCMakeString(d) << "\"";
        }
        f << " \"DEKI_FAST_ATTR=\" \"DEKI_SCREEN_WIDTH=" << config.screenWidth
          << "\" \"DEKI_SCREEN_HEIGHT=" << config.screenHeight << "\")\n"
          << "    foreach(_OUTDIR ${_RC_PKG_OUTDIRS})\n"
          << "        file(GLOB _RC_GEN_SRCS \"${_OUTDIR}/*.gen.cpp\")\n"
          << "        list(APPEND _ALL_PACKAGE_SOURCES ${_RC_GEN_SRCS})\n"
          << "    endforeach()\n"
          << "endif()\n\n";

        // DekiRegisterProjectPackages(): the static package registration a
        // firmware build uses. The engine links its own empty system-init
        // stub here, as in the desktop build, so the init calls go inline.
        const std::string initName =
            fs::path(CMakeGen::GeneratePackageInitFile(root / "main", allPackages, activeIds,
                                                       fs::path(GetSourceDirectory(projectPath)),
                                                       /*engineDefinesSystemInit=*/true))
                .filename()
                .string();

        f << "tactility_component_register(SRCS\n"
          << "    \"${DEKI_ENGINE_PATH}/entry/Main.cpp\"\n"
          << "    \"${CMAKE_CURRENT_LIST_DIR}/" << initName << "\"\n"
          << "    ${PROJECT_SOURCES}\n"
          << "    ${_ALL_PACKAGE_SOURCES})\n\n";

        f << "foreach(_RC_TAG ${_RC_PKG_TAGS})\n"
          << "    string(MAKE_C_IDENTIFIER \"${_RC_TAG}\" _RC_TAGID)\n"
          << "    if(DEKI_RC_TARGETS_${_RC_TAGID})\n"
          << "        add_dependencies(${PROJECT_NAME} ${DEKI_RC_TARGETS_${_RC_TAGID}})\n"
          << "    endif()\n"
          << "endforeach()\n\n";

        // Package directories before the game's src/, as in every other
        // backend: a package's generated reflection includes its headers
        // unqualified, and a game header of the same name must not win.
        f << "target_include_directories(${PROJECT_NAME} PRIVATE\n"
          << "    \"${DEKI_ENGINE_PATH}/include\"\n"
          << "    \"${DEKI_ENGINE_PATH}/third_party\"\n"
          << "    \"${DEKI_PROJECT_ROOT}/packages\"\n"
          << "    ${PACKAGE_INCLUDE_DIRS}\n"
          << "    \"${DEKI_PROJECT_ROOT}/src\")\n\n";

        // The app id, which only the entry point reads (TactilityApp.cpp), so
        // it stays out of the reflection's defines above.
        f << "target_compile_definitions(${PROJECT_NAME} PRIVATE\n"
          << "    \"" << CMakeGen::EscapeCMakeString("DEKI_TACTILITY_APP_ID=\"" + config.Option("appId") + "\"")
          << "\"\n";
        for (const auto& d : defines)
        {
            f << "    \"" << CMakeGen::EscapeCMakeString(d) << "\"\n";
        }
        f << "    ${PACKAGE_DEFINES})\n\n";

        if (!config.cxxFlags.empty())
        {
            f << "target_compile_options(${PROJECT_NAME} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:";
            for (const auto& flag : config.cxxFlags)
            {
                if (flag.rfind("-std=", 0) != 0)
                {
                    f << " " << flag;
                }
            }
            f << ">)\n";
        }

        // The app is loaded into the simulator's own process, which exports
        // every one of its symbols so apps can reach Tactility. Some of the
        // engine's third-party code (a JSON parser, an image decoder) may
        // exist there too, under the same names; -Bsymbolic keeps the app's
        // calls on its own copies rather than whatever the host has.
        f << "target_link_options(${PROJECT_NAME} PRIVATE \"-Wl,-Bsymbolic\")\n"
          << "target_link_libraries(${PROJECT_NAME} PRIVATE deki-engine-core ${_ALL_SYSTEM_LIBS})\n";

        return CMakeGen::WriteIfChanged(root / "main" / "CMakeLists.txt", f.str());
    }

    // The device app: the game as the ESP-IDF component elf_loader links into
    // the relocatable ELF Tactility loads. The same sources as the ESP32
    // firmware's main component, with two differences. It registers through
    // the SDK's tactility_component_register(), which adds the SDK. And it
    // does not define ESP32: that define selects the packages' ESP-IDF
    // drivers, and on Tactility the OS owns the hardware, so they compile to
    // the same stubs as on the desktop and the game reaches the hardware
    // through this package's providers.
    bool GenerateDeviceComponent(const std::string& projectPath, const fs::path& root, const PlatformConfig& config,
                                 const std::vector<std::string>& packageDefines)
    {
        const std::string enginePath = ToCMakePath(EditorSettings::GetEnginePath());
        if (enginePath.empty())
        {
            DEKI_LOG_ERROR("Tactility backend: the editor cannot find its engine sources");
            return false;
        }

        const auto allPackages = CMakeGen::ScanPackageManifests(projectPath);

        // The packages the platform always needs (this one), whether or not a
        // scene names one of their components, as the firmware does.
        std::vector<std::string> allDefines = packageDefines;
        for (const auto& id : config.requiresPackages)
        {
            for (const auto& pkg : allPackages)
            {
                if ((pkg.id == id || pkg.dirName == id) && !pkg.buildDefine.empty() &&
                    std::find(allDefines.begin(), allDefines.end(), pkg.buildDefine) == allDefines.end())
                {
                    allDefines.push_back(pkg.buildDefine);
                }
            }
        }
        const auto activeIds = CMakeGen::ResolveActivePackages(allPackages, allDefines, config.Capabilities());

        // What the store reads about this app, from what this build is.
        std::vector<std::string> needs;
        if (!DeviceNeedsOf(projectPath, allPackages, activeIds, needs))
        {
            return false;
        }
        if (!WriteStoreDescription(fs::path(GetBootPayloadDirectory(projectPath)), config,
                                   AppNameFor(projectPath, config), needs))
        {
            DEKI_LOG_ERROR("Tactility backend: could not write deki-app.json into the app's assets");
            return false;
        }

        std::string transformWhy;
        const std::vector<std::string> transformDefines = CMakeGen::TransformDefines(
            CMakeGen::ResolveProjectTransformWidth(allPackages, CMakeGen::ReadProjectTags(projectPath), &transformWhy));

        const StripPlan strip = ComputeStripPlan(projectPath, config.id);
        for (const auto& w : strip.warnings)
        {
            DEKI_LOG_WARNING("%s", w.c_str());
        }

        std::ostringstream f;
        f << "# Generated by the Deki Tactility builder. Do not edit.\n"
          << "# " << config.displayName << ": the game as the component elf_loader links into the app.\n\n";

        // Registered first, with only the entry point, as in the firmware.
        // ESP-IDF first runs this file as a script to collect requirements,
        // and the register call ends that pass: everything after it (globs
        // with CONFIGURE_DEPENDS, targets) is invalid in script mode. That
        // script knows nothing of the project, so the SDK's CMake, which
        // defines the register call, is included here too, as Tactility's own
        // apps do. http-module only for its headers (an app links none of
        // Tactility's libraries; the loader finds the calls in the firmware):
        // a game with deki-http downloads through it (TactilityHttpClient.h).
        f << "include(\"$ENV{TACTILITY_SDK_PATH}/TactilitySDK.cmake\")\n"
          << "tactility_component_register(\n"
          << "    SRCS \"" << enginePath << "/entry/Main.cpp\"\n"
          << "    INCLUDE_DIRS \".\"\n"
          << "    REQUIRES http-module)\n\n";

        // Absolute, and rewritten on every build: app.py runs the
        // configure itself, so nothing can be passed on its command line.
        f << "set(DEKI_PROJECT_PATH \"" << ToCMakePath(projectPath) << "\")\n"
          << "set(DEKI_ENGINE_PATH \"" << enginePath << "\")\n\n";

        CMakeGen::EmitEngineCoreSourceCollection(f);
        f << "message(STATUS \"Deki stripping: " << CMakeGen::EscapeCMakeString(strip.summary) << "\")\n";
        CMakeGen::EmitActivePackageSources(f, allPackages, activeIds, strip.SourceExcludeRegexes(),
                                           strip.AnythingStripped());
        CMakeGen::EmitGeneratedFileSources(f, enginePath, allPackages, activeIds);

        const fs::path initPath = CMakeGen::GeneratePackageInitFile(root / "main", allPackages, activeIds,
                                                                    fs::path(GetSourceDirectory(projectPath)));
        f << "list(APPEND DEKI_ENGINE_SOURCES \"${CMAKE_CURRENT_LIST_DIR}/" << initPath.filename().string() << "\")\n";

        CMakeGen::EmitProjectSourceCollection(f, "${DEKI_PROJECT_PATH}/src", /*excludePluginExports=*/true);

        f << "\ntarget_sources(${COMPONENT_LIB} PRIVATE ${DEKI_ENGINE_SOURCES} ${PROJECT_SOURCES})\n";

        // When something is stripped, the reflection tables the editor left in
        // each package's generated/ (made with every feature present) would
        // name components this build does not compile, so they are made again
        // with the same exclusions, as the firmware does. The generator parses
        // the package headers as a host program, under the configuration's
        // defines only: DEKI_TACTILITY_TARGET would pull in the SDK's headers,
        // which only the cross compiler can read, and no reflected type
        // depends on it.
        if (strip.AnythingStripped())
        {
            std::string dirs, tags, prefixes, outdirs;
            for (const auto& pkg : allPackages)
            {
                if (activeIds.count(pkg.id) == 0 || pkg.packagePrefix.empty())
                {
                    continue;
                }
                dirs += " \"${DEKI_PROJECT_PATH}/packages/" + pkg.dirName + "\"";
                tags += " \"" + pkg.dirName + "\"";
                prefixes += " \"" + pkg.packagePrefix + "\"";
                outdirs += " \"${CMAKE_BINARY_DIR}/refl/" + pkg.dirName + "/generated\"";
            }
            // Only a non-empty environment value: an empty normal variable
            // would make the find_program below skip its search (CMP0125).
            f << "\nif(NOT DEKI_GXX16 AND NOT \"$ENV{DEKI_GXX16}\" STREQUAL \"\")\n"
                 "    set(DEKI_GXX16 \"$ENV{DEKI_GXX16}\")\nendif()\n"
              << "if(NOT DEKI_GXX16)\n    find_program(DEKI_GXX16 NAMES g++-16 g++)\nendif()\n"
              << "if(NOT DEKI_GXX16)\n"
                 "    message(FATAL_ERROR \"Stripping regenerates the reflection tables and needs GCC 16.1+: set "
                 "DEKI_GXX16, or turn stripping off in the Build panel.\")\n"
                 "endif()\n"
              << "include(\"${DEKI_ENGINE_PATH}/cmake/DekiReflectionCodegen.cmake\")\n"
              << "deki_reflection_codegen(\n"
              << "    UNIT_PREFIX \"tactility\"\n"
              << "    PACKAGE_DIRS" << dirs << "\n"
              << "    PACKAGE_TAGS" << tags << "\n"
              << "    PACKAGE_PREFIXES" << prefixes << "\n"
              << "    PACKAGE_OUTDIRS" << outdirs << "\n"
              << "    GENERATOR_SRC \"${DEKI_ENGINE_PATH}/tools/reflection_codegen.cpp\" GXX \"${DEKI_GXX16}\"\n"
              << "    INCLUDE_DIRS ${DEKI_PACKAGE_INCLUDE_DIRS} \"${DEKI_ENGINE_PATH}/include\" "
                 "\"${DEKI_ENGINE_PATH}/third_party\" \"${DEKI_PROJECT_PATH}/packages\" \"${DEKI_PROJECT_PATH}/src\"\n";
            const auto codegenExcludes = strip.CodegenExcludeRegexes();
            if (!codegenExcludes.empty())
            {
                f << "    EXCLUDE_REGEX";
                for (const auto& rx : codegenExcludes)
                {
                    f << " \"" << CMakeGen::EscapeCMakeString(rx) << "\"";
                }
                f << "\n";
            }
            f << "    DEFINES \"DEKI_FAST_ATTR=\"";
            for (const auto& d : transformDefines)
            {
                f << " " << d;
            }
            for (const auto& d : allDefines)
            {
                f << " " << d;
            }
            f << ")\n"
              << "set(_DEKI_GEN_SRCS \"\")\n"
              << "foreach(_OUTDIR" << outdirs << ")\n"
              << "    file(GLOB _g \"${_OUTDIR}/*.gen.cpp\")\n"
              << "    list(APPEND _DEKI_GEN_SRCS ${_g})\n"
              << "    get_filename_component(_REFL_DIR \"${_OUTDIR}\" DIRECTORY)\n"
              << "    target_include_directories(${COMPONENT_LIB} PRIVATE \"${_REFL_DIR}\")\n"
              << "endforeach()\n"
              << "target_sources(${COMPONENT_LIB} PRIVATE ${_DEKI_GEN_SRCS})\n"
              // Generate before compiling what is generated, or ninja may
              // compile the last build's tables first.
              << "foreach(_TAG" << tags << ")\n"
              << "    string(MAKE_C_IDENTIFIER \"${_TAG}\" _RC_TAGID)\n"
              << "    add_dependencies(${COMPONENT_LIB} ${DEKI_RC_TARGETS_${_RC_TAGID}})\n"
              << "endforeach()\n";
        }

        CMakeGen::EmitIncludePaths(f, "${COMPONENT_LIB}", "${DEKI_PROJECT_PATH}/src");
        CMakeGen::EmitPlatformDefines(f, "${COMPONENT_LIB}", config, allDefines);

        f << "\nmessage(STATUS \"Deki transform: " << CMakeGen::EscapeCMakeString(transformWhy) << "\")\n"
          << "target_compile_definitions(${COMPONENT_LIB} PRIVATE\n"
          << "    DEKI_TACTILITY_TARGET\n"
          // A relocated ELF has no IRAM placement to ask for, and no
          // thread-local storage: elf_loader would leave it addressing the
          // firmware's (deki/ThreadLocal.h).
          << "    \"DEKI_FAST_ATTR=\"\n"
          << "    DEKI_NO_THREAD_LOCAL\n"
          << "    \"DEKI_SCREEN_WIDTH=" << config.screenWidth << "\"\n"
          << "    \"DEKI_SCREEN_HEIGHT=" << config.screenHeight << "\"\n"
          << "    \"" << CMakeGen::EscapeCMakeString("DEKI_TACTILITY_APP_ID=\"" + config.Option("appId") + "\"")
          << "\"\n";
        for (const auto& d : transformDefines)
        {
            f << "    " << d << "\n";
        }
        if (m_BuildOptions.enableLogging)
        {
            f << "    DEKI_LOG_ENABLED\n";
        }
        if (m_BuildOptions.enableInternalLogging)
        {
            f << "    DEKI_LOG_INTERNAL_ENABLED\n";
        }
        f << ")\n";

        if (!config.cxxFlags.empty())
        {
            f << "target_compile_options(${COMPONENT_LIB} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:";
            for (const auto& flag : config.cxxFlags)
            {
                if (flag.rfind("-std=", 0) != 0)
                {
                    f << " " << flag;
                }
            }
            f << ">)\n";
        }

        return CMakeGen::WriteIfChanged(root / "main" / "CMakeLists.txt", f.str());
    }

    // The device app's imports against what Tactility exports to apps. An
    // empty string when the app will load as far as its symbols go.
    std::string CheckDeviceImports(const fs::path& elf, const std::string& platform, const BuildOutputCallback& out)
    {
        const ElfImports imports = ReadElfImports(elf);
        if (!imports.error.empty())
        {
            return "could not read the app's ELF: " + imports.error;
        }
        if (!imports.exported.empty())
        {
            return "the app exports " + std::to_string(imports.exported.size()) + " symbol" +
                   (imports.exported.size() == 1 ? "" : "s") + " (the first: " + imports.exported.front() +
                   "); elf_loader would look them up in the firmware and refuse the app. The link's version "
                   "script (link/tactility-app.map) should keep them local";
        }
        if (imports.hasTls)
        {
            return "the app has thread-local variables, which elf_loader cannot place; a thread_local in the "
                   "game or a package must be an ordinary static on Tactility (DEKI_THREAD_LOCAL, "
                   "deki/ThreadLocal.h)";
        }

        std::string exportsError;
        const std::vector<std::string> exports = TactilitySdk::AppExports(platform, exportsError);
        if (exports.empty())
        {
            // A check that cannot run is reported, not passed off as a pass.
            Report(out, "Not checking the app's imports: " + exportsError, true);
            return {};
        }

        std::vector<std::string> missing;
        for (const auto& name : imports.undefined)
        {
            if (!std::binary_search(exports.begin(), exports.end(), name))
            {
                missing.push_back(name);
            }
        }
        if (missing.empty())
        {
            Report(out,
                   "All " + std::to_string(imports.undefined.size()) +
                       " of the app's imports are exported by Tactility " + TactilityPin::kVersion,
                   false);
            return {};
        }
        std::sort(missing.begin(), missing.end());
        missing.erase(std::unique(missing.begin(), missing.end()), missing.end());
        for (const auto& name : missing)
        {
            Report(out, "  not exported by Tactility: " + name, true);
        }
        return std::to_string(missing.size()) + " function" + (missing.size() == 1 ? "" : "s") + " the app calls " +
               (missing.size() == 1 ? "is" : "are") +
               " not exported by Tactility, so the device would refuse to load it (listed above). "
               "Keep the code that needs them out of a Tactility build, or define them in "
               "deki-tactility-integration's TactilityLibc.c / TactilityLibcxx.cpp.";
    }

    void Report(const BuildOutputCallback& out, const std::string& line, bool isError)
    {
        if (out)
        {
            out(line, isError);
        }
    }

    void Fail(const BuildOutputCallback& out, const BuildProgressCallback& progress, const std::string& error)
    {
        Report(out, error, true);
        SetError(error);
        if (progress)
        {
            progress(GetProgress());
        }
    }

    /// The host GCC 16 the reflection generator runs on, for a device build
    /// that regenerates it: DEKI_GXX16, else where MSYS2 puts it, as the
    /// ESP32 builder looks. Empty when there is none; the build then says so.
    static std::string HostGxx16()
    {
        if (const char* fromEnv = std::getenv("DEKI_GXX16"); fromEnv && *fromEnv)
        {
            return fromEnv;
        }
#ifdef _WIN32
        std::error_code ec;
        for (const char* candidate :
             { "C:/msys64/mingw64/bin/g++.exe", "C:/mingw64/bin/g++.exe", "C:/MinGW/bin/g++.exe" })
        {
            if (fs::exists(candidate, ec))
            {
                return candidate;
            }
        }
#endif
        return {};
    }

    // This package's own directory in the project, where tools/tt.py lives.
    static fs::path PackageDir(const std::string& projectPath)
    {
        for (const auto& pkg : CMakeGen::ScanPackageManifests(projectPath))
        {
            if (pkg.id == "deki-tactility-integration")
            {
                return fs::path(projectPath) / "packages" / pkg.dirName;
            }
        }
        return {};
    }

    // tools/tt.py, which installs on a device over Wi-Fi. Plain Python: no
    // ESP-IDF environment and no pip packages.
    static std::string TtCommand(const fs::path& tt, const std::string& args)
    {
#ifdef _WIN32
        return "set \"PYTHONUTF8=1\" && python \"" + tt.string() + "\" " + args;
#else
        return "PYTHONUTF8=1 python3 \"" + tt.string() + "\" " + args;
#endif
    }

    // build/<platform>/export: what a player needs to put the game on a
    // device without the editor: the .app, tt.py, and a script that installs
    // the one with the other. The .app also installs from the device's Files
    // app, copied onto its SD card.
    std::string WriteExport(const std::string& projectPath, const fs::path& root, const fs::path& app) const
    {
        const fs::path exportDir = root / "export";
        const fs::path tt = PackageDir(projectPath) / "tools" / "tt.py";
        std::error_code ec;
        fs::remove_all(exportDir, ec);
        fs::create_directories(exportDir, ec);
        if (!fs::is_regular_file(tt, ec))
        {
            return "tools/tt.py is missing from the deki-tactility-integration package";
        }
        fs::copy_file(app, exportDir / app.filename(), fs::copy_options::overwrite_existing, ec);
        if (!ec)
        {
            fs::copy_file(tt, exportDir / "tt.py", fs::copy_options::overwrite_existing, ec);
        }
        if (ec)
        {
            return "could not write " + exportDir.string() + ": " + ec.message();
        }

        const std::string name = AppNameFor(projectPath, m_PlatformConfig);
        const std::string appId = m_PlatformConfig.Option("appId");
        {
            std::ofstream f(exportDir / "install.bat", std::ios::binary);
            f << "@echo off\r\n"
              << "rem Installs " << name << " on a Tactility device: over USB when it is on USB as a\r\n"
              << "rem drive (Settings, USB), else over Wi-Fi. install.bat 192.168.1.50 picks a device.\r\n"
              << "cd /d \"%~dp0\"\r\n"
              << "if \"%~1\"==\"\" (python tt.py install --run) else (python tt.py install --run --host %1)\r\n"
              << "pause\r\n";
        }
        {
            std::ofstream f(exportDir / "install.sh", std::ios::binary);
            f << "#!/bin/sh\n"
              << "# Installs " << name << " on a Tactility device: over USB when it is on USB as a\n"
              << "# drive (Settings > USB), else over Wi-Fi. ./install.sh 192.168.1.50 picks a device.\n"
              << "cd \"$(dirname \"$0\")\"\n"
              << "if [ -z \"$1\" ]; then exec python3 tt.py install --run; fi\n"
              << "exec python3 tt.py install --run --host \"$1\"\n";
        }
        fs::permissions(exportDir / "install.sh",
                        fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add,
                        ec);
        {
            std::ofstream f(exportDir / "README.txt", std::ios::binary);
            f << name << " for Tactility\n"
              << "\n"
              << "Run install.bat (Windows) or ./install.sh. Needs Python 3. It installs over\n"
              << "USB when the device is on USB as a drive, else over Wi-Fi.\n"
              << "\n"
              << "Over USB:\n"
              << "  1. Plug the device in. On it: Settings > USB > mass storage (SD card).\n"
              << "     It restarts as a USB drive.\n"
              << "  2. Run the installer, then eject the drive and reset the device.\n"
              << "\n"
              << "Over Wi-Fi:\n"
              << "  1. On the device, connect to Wi-Fi and switch on Settings > Development.\n"
              << "  2. Run the installer on a computer on the same network. It finds the device,\n"
              << "     installs the game and starts it. The first time, accept the computer on\n"
              << "     the device's screen.\n"
              << "\n"
              << "tt.py does more: python tt.py find | info | install | run " << appId << " | uninstall " << appId
              << "\n"
              << "\n"
              << "From the SD card: copy " << app.filename().string()
              << " onto the device's SD card and open it in the Files app.\n";
        }
        return {};
    }

    // The SDK's app.py, run in the app directory with the SDK it came with:
    // TACTILITY_SDK_PATH names the folder holding sdk/<version>/, and
    // TACTILITY_SDK_VERSION the version, as Tactility's tt sets them. The simulator's compiler is the one its SDK was
    // built with (TactilitySdk::Build finds it the same way); a device app
    // builds in ESP-IDF's environment, at the version the SDK records.
    std::string ToolCommand(const fs::path& root, const std::string& args) const
    {
        const bool device = !IsSimulator();
#ifdef _WIN32
        const fs::path script = root / "tactility-tool.bat";
        std::ofstream f(script, std::ios::binary | std::ios::trunc);
        f << "@echo off\r\n";
        if (device)
        {
            // First, so the %PATH% expansions below read a PATH cmd can parse.
            f << TactilitySdk::PathRepairScript();
            // The reflection generator's compiler, and its directory on PATH:
            // cc1plus finds its DLLs through PATH. Before the export, which
            // puts ESP-IDF's own tools in front of it.
            const std::string gxx = HostGxx16();
            if (!gxx.empty())
            {
                std::string dir = fs::path(gxx).parent_path().string();
                std::replace(dir.begin(), dir.end(), '/', '\\');
                f << "set \"DEKI_GXX16=" << gxx << "\"\r\n"
                  << "set \"PATH=%PATH%;" << dir << "\"\r\n";
            }
            f << TactilitySdk::IdfEnvironmentScript(IdfPath())
              << "set \"ESP_IDF_VERSION=" << TactilityPin::kIdfMajorMinor << "\"\r\n";
        }
        // UTF-8 out: app.py prints emoji status marks, which a pipe's
        // default code page cannot encode, and Deploy() reads its "❌".
        f << "set \"PYTHONUTF8=1\"\r\n"
          << "set \"PYTHONIOENCODING=utf-8\"\r\n"
          << "set \"TACTILITY_SDK_PATH=" << TactilitySdk::Root() << "\"\r\n"
          << "set \"TACTILITY_SDK_VERSION=" << TactilityPin::kVersion << "\"\r\n"
          << "cd /d \"" << root.string() << "\" || exit /b 1\r\n"
          << "python \"" << TactilitySdk::ToolDir() << "/app.py\" " << args << "\r\n";
        return "call \"" + script.string() + "\"";
#else
        const fs::path script = root / "tactility-tool.sh";
        std::ofstream f(script, std::ios::binary | std::ios::trunc);
        f << "set -e\n";
        if (device)
        {
            f << TactilitySdk::IdfEnvironmentScript(IdfPath())
              << "export ESP_IDF_VERSION=" << TactilityPin::kIdfMajorMinor << "\n";
        }
        else
        {
            f << "unset ESP_IDF_VERSION IDF_PATH\n"
              << "export CXX=$(command -v g++-16 || command -v g++)\n"
              << "export CC=$(command -v gcc-16 || command -v gcc)\n";
        }
        f << "export TACTILITY_SDK_PATH=\"" << TactilitySdk::Root() << "\"\n"
          << "export TACTILITY_SDK_VERSION=" << TactilityPin::kVersion << "\n"
          << "cd \"" << root.string() << "\"\n"
          << "exec python3 \"" << TactilitySdk::ToolDir() << "/app.py\" " << args << "\n";
        return "sh \"" + script.string() + "\"";
#endif
    }

    void DoBuild(const std::string& projectPath, BuildOutputCallback out, BuildProgressCallback progress)
    {
        SetProgress(BuildState::Building, "Building the Tactility app", 0.0f);
        if (progress)
        {
            progress(GetProgress());
        }

        const std::string platform = SdkPlatformOf(m_PlatformConfig);
#ifdef _WIN32
        if (TactilitySdk::IsPosix(platform))
        {
            return Fail(out, progress, "The Tactility simulator app builds on Linux only");
        }
#endif
        const fs::path root = GetBuildDirectory(projectPath);
        const fs::path assets = root / "assets";
        std::error_code ec;

        // The boot payload and the assets (assets/assets/, F:/assets/ in the
        // app) were exported into assets/ before the build files were
        // generated.
        if (!fs::is_regular_file(assets / "project_data.bin", ec) ||
            !fs::is_regular_file(assets / "assets" / "asset_table.bin", ec))
        {
            return Fail(out, progress,
                        "No boot payload and assets in " + assets.string() + "; build through the editor");
        }

        const int code = RunShellCommand(
            ToolCommand(root, "build -a " + platform), root.string(),
            [&out](const std::string& line)
            {
                if (out)
                {
                    out(line, false);
                }
            },
            &m_CancelRequested);
        if (m_CancelRequested)
        {
            return Fail(out, progress, "Cancelled");
        }
        if (code != 0)
        {
            return Fail(out, progress, "app.py build failed (exit code " + std::to_string(code) + ")");
        }

        const fs::path app = root / "build" / (m_PlatformConfig.Option("appId") + ".app");
        if (!fs::is_regular_file(app, ec))
        {
            return Fail(out, progress, "app.py finished but " + app.string() + " is missing");
        }

        // A device refuses to load an app that names a symbol its firmware
        // does not export, and says so only in its own log. So the build says
        // it first, with the names.
        if (!TactilitySdk::IsPosix(platform))
        {
            const fs::path elf =
                root / "build" / ("cmake-build-" + platform) / (m_PlatformConfig.Option("appId") + ".app.elf");
            if (const std::string error = CheckDeviceImports(elf, platform, out); !error.empty())
            {
                std::error_code removeEc;
                fs::remove(app, removeEc);  // not an app Tactility would load
                return Fail(out, progress, error);
            }
        }

        if (!TactilitySdk::IsPosix(platform))
        {
            if (const std::string error = WriteExport(projectPath, root, app); !error.empty())
            {
                return Fail(out, progress, error);
            }
            Report(out, "Exported to " + (root / "export").string() + " with tt.py, for installing over USB or Wi-Fi",
                   false);
        }

        Report(out, "Built " + app.string(), false);
        SetProgress(BuildState::Completed, "Built " + app.filename().string(), 1.0f);
        if (progress)
        {
            progress(GetProgress());
        }
    }

    void DoDeploy(const std::string& projectPath, const std::string& host, BuildOutputCallback out,
                  BuildProgressCallback progress)
    {
        SetProgress(BuildState::Deploying,
                    "Installing on " + (host.empty() ? std::string("a device on the network") : host), 0.0f);
        if (progress)
        {
            progress(GetProgress());
        }

        const fs::path root = GetBuildDirectory(projectPath);
        std::error_code ec;
        if (!fs::is_regular_file(root / "build" / (m_PlatformConfig.Option("appId") + ".app"), ec))
        {
            return Fail(out, progress, "Nothing to install: build the app first");
        }

        // A simulator on this machine is started at the platform's screen size
        // if none is running; one that is running is used as it is.
        if (IsSimulator() && (host == "localhost" || host == "127.0.0.1"))
        {
            const std::string error = TactilitySdk::EnsureSimulator(
                m_PlatformConfig.screenWidth, m_PlatformConfig.screenHeight,
                [&out](const std::string& line)
                {
                    if (out)
                    {
                        out(line, false);
                    }
                },
                &m_CancelRequested);
            if (!error.empty())
            {
                return Fail(out, progress, error);
            }
        }

        // The simulator installs the way a device on Wi-Fi does: its
        // development server is the same. The first time, it asks on its
        // screen whether to accept this computer.
        return DeployToDevice(projectPath, root, host, out, progress);
    }

    // A device over Wi-Fi (or the simulator), through tt.py, which needs no
    // pip packages and asks nothing in the terminal. An empty host lets tt.py
    // find the first device on the network. tt.py exits non-zero when
    // anything fails.
    void DeployToDevice(const std::string& projectPath, const fs::path& root, const std::string& host,
                        BuildOutputCallback out, BuildProgressCallback progress)
    {
        const fs::path tt = PackageDir(projectPath) / "tools" / "tt.py";
        std::error_code ec;
        if (!fs::is_regular_file(tt, ec))
        {
            return Fail(out, progress, "tools/tt.py is missing from the deki-tactility-integration package");
        }
        const fs::path app = root / "build" / (m_PlatformConfig.Option("appId") + ".app");
        std::string args = "install \"" + app.string() + "\"";
        const bool usb = host.rfind("usb:", 0) == 0;
        if (usb)
        {
            args += " --usb --drive \"" + host.substr(4) + "\"";
        }
        else if (!host.empty())
        {
            args += " --host " + host;
        }
        const int code = RunShellCommand(
            TtCommand(tt, args), root.string(),
            [&out](const std::string& line)
            {
                if (out)
                {
                    out(line, false);
                }
            },
            &m_CancelRequested);
        if (code != 0)
        {
            return Fail(out, progress,
                        "Installing on " + (host.empty() ? std::string("a device on this network") : host) +
                            " failed; tt.py says why above. Over USB the device must be in mass storage "
                            "mode (Settings > USB); over Wi-Fi, on the network with Settings > Development on.");
        }

        const std::string name = AppNameFor(projectPath, m_PlatformConfig);
        Report(out,
               usb ? "Installed '" + name +
                         "' on the SD card; eject it and reset the device, then open it from the Apps menu"
                   : "Installed '" + name + "'; open it from the device's Apps menu",
               false);
        SetProgress(BuildState::Completed, "Installed", 1.0f);
        if (progress)
        {
            progress(GetProgress());
        }
    }

    std::thread m_SdkThread;
    std::atomic<bool> m_SdkBusy{ false };
    std::atomic<bool> m_SdkCancel{ false };
};

}  // namespace
}  // namespace DekiEditor

extern "C"
{
    DEKI_BUILDER_API const DekiBuilderAbi* DekiBuilderGetAbi()
    {
        static const DekiBuilderAbi kAbi =
            DekiBuilderThisAbi(static_cast<uint32_t>(sizeof(DekiEditor::PlatformConfig)),
                               static_cast<uint32_t>(sizeof(DekiEditor::CMakeGen::PackageEntry)));
        return &kAbi;
    }

    DEKI_BUILDER_API const char* DekiBuilderGetName()
    {
        return "Deki Tactility Builder";
    }
    DEKI_BUILDER_API const char* DekiBuilderGetVersion()
    {
        return "0.2.0";
    }
    DEKI_BUILDER_API int DekiBuilderGetBuilderCount()
    {
        return 1;
    }

    DEKI_BUILDER_API DekiEditor::ITargetBuilder* DekiBuilderCreateBuilder(int index)
    {
        return index == 0 ? new DekiEditor::TactilityBuilder() : nullptr;
    }

    DEKI_BUILDER_API void DekiBuilderDestroyBuilder(DekiEditor::ITargetBuilder* builder)
    {
        delete builder;  // in this module: its vtable and operator delete live here
    }

}  // extern "C"
