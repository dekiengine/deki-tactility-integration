// The Tactility app's entry point.
//
// Tactility runs an external app by loading its binary and calling its main()
// on the app's own task: a relocated ELF on a device, a dlopen()ed shared
// object in the simulator. This is that main(). It sets up the providers the
// engine needs, hooks the OS's close request into the engine's main loop, and
// runs the game through Deki::Main() like every other target.
//
// What an app build ships, and where the engine finds it:
//   assets/          (F:/) the boot payload: project_data.bin and boot.scene
//   assets/assets/   (F:/assets/) the asset export: asset_table.bin,
//                    pack_index.bin and the assets themselves
// S:/ is the app's user data directory, the one place it may write.
//
// A game with deki-http gets Tactility's own download as its HTTP client
// (TactilityHttpClient.h).
//
// The log goes to the serial console, which a device in someone's hand has
// no cable to; so warnings and errors also go to deki.log in S:/, new each
// run, which "tt pull" copies off the device.

#if defined(DEKI_TACTILITY_TARGET) && !defined(DEKI_EDITOR)

#include <deki/Engine.h>
#include <deki/LogSystem.h>
#include <deki/Main.h>
#include <deki/Time.h>
#include <deki/providers/FileSystem.h>
#include <deki/providers/IFileSystem.h>
#include <deki/providers/Memory.h>

#include <sys/stat.h>

#include <cstdio>
#include <memory>
#include <mutex>
#include <string>

#include "TactilityAudio.h"
#include "TactilityFileSystem.h"
#include "TactilityHttpClient.h"
#include "TactilityLoRa.h"
#include "TactilityMemoryProvider.h"
#include "TactilityRuntime.h"
#include "TactilityTimeProvider.h"

#if DEKI_TACTILITY_HAS_HTTP
#include "DekiHttp.h"  // from deki-http
#endif

extern "C"
{
#include <app/event.h>
#include <app/paths.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/log.h>
}

#ifndef DEKI_TACTILITY_APP_ID
#error "DEKI_TACTILITY_APP_ID must name the app (the Tactility builder defines it from the platform's appId)"
#endif

namespace DekiTactility
{
namespace
{

constexpr const char* kTag = "Deki";

// The OS asks an app to close through an app event, and an app that does not
// listen cannot be closed. The engine's loop polls for it every frame and
// stops when one arrives.
struct CloseListener
{
    TaskEventGroup group{};
    AppEventSubscription subscription{};
    bool subscribed = false;

    bool Subscribe()
    {
        task_event_group_construct(&group);
        subscribed = app_event_subscribe(&subscription, &group) == ERROR_NONE;
        return subscribed;
    }

    bool CloseRequested()
    {
        AppEvent event{};
        while (subscribed && app_event_poll(&subscription, &event) == ERROR_NONE)
        {
            if (event.type == APP_EVENT_CLOSE)
            {
                return true;
            }
        }
        return false;
    }

    ~CloseListener()
    {
        if (subscribed)
        {
            app_event_unsubscribe(&subscription);
        }
        task_event_group_destruct(&group);
    }
};

}  // namespace
}  // namespace DekiTactility

using namespace DekiTactility;

namespace
{

// deki.log in the app's data folder, emptied: the folder and its parents
// made first, as on a first run nothing has made them yet.
FILE* OpenLogFile()
{
    char folder[256] = {};
    if (app_paths_get_user_data_directory(DEKI_TACTILITY_APP_ID, folder, sizeof(folder)) != ERROR_NONE)
    {
        return nullptr;
    }
    const std::string path = folder;
    for (size_t slash = path.find('/', 1); slash != std::string::npos; slash = path.find('/', slash + 1))
    {
        mkdir(path.substr(0, slash).c_str(), 0777);  // already there is fine
    }
    mkdir(path.c_str(), 0777);
    return std::fopen((path + "/deki.log").c_str(), "w");
}

int RunGame()
{
    static FILE* logFile = OpenLogFile();
    static std::mutex logLock;  // the game's threads log too
    Deki::LogSystem::SetLogCallback(
        [](Deki::LogLevel level, const std::string& msg, const char*, int)
        {
            if (level == Deki::LogLevel::Error)
            {
                LOG_E(kTag, "%s", msg.c_str());
            }
            else if (level == Deki::LogLevel::Warning)
            {
                LOG_W(kTag, "%s", msg.c_str());
            }
            else
            {
                LOG_I(kTag, "%s", msg.c_str());
                return;
            }
            if (logFile)
            {
                std::lock_guard<std::mutex> lock(logLock);
                std::fprintf(logFile, "%s %s\n", level == Deki::LogLevel::Error ? "E" : "W", msg.c_str());
                std::fflush(logFile);
            }
        });

    CloseListener close;
    if (!close.Subscribe())
    {
        LOG_E(kTag, "Could not subscribe to app events; the OS would have no way to close the game");
        return 1;
    }

    // Providers first: Engine::Initialize() initialises them, then finds the
    // assets in F:/assets/.
    Deki::Memory::SetBackend(new TactilityMemoryProvider());
    Deki::Time::SetTimeProvider(std::make_unique<TactilityTimeProvider>());
    if (!Deki::FileSystem::SetFileSystem(new TactilityFileSystem(DEKI_TACTILITY_APP_ID)))
    {
        return 1;
    }

#if DEKI_TACTILITY_HAS_HTTP
    // Unless the game set up a client of its own.
    TactilityHttpClient http(DEKI_TACTILITY_APP_ID);
    const bool ownHttp = !DekiHttp::GetCurrent();
    if (ownHttp)
    {
        DekiHttp::SetCurrent(&http);
    }
#endif

    Deki::Engine::GetInstance().RegisterUpdate(
        [&close](uint32_t)
        {
            if (close.CloseRequested())
            {
                Deki::Engine::GetInstance().StopMainLoop();
            }
        });

    const int result = Deki::Main();
    // The speaker's output is the device's only one: give it back.
    ShutdownAudio();
    // And the radio, which the mesh cannot use until it is given back.
    ShutdownLoRa();
#if DEKI_TACTILITY_HAS_HTTP
    if (ownHttp && DekiHttp::GetCurrent() == &http)
    {
        DekiHttp::SetCurrent(nullptr);
    }
#endif
    return result;
}

}  // namespace

extern "C" int main([[maybe_unused]] int argc, [[maybe_unused]] char* argv[])
{
    // Before anything touches a static: on a device nothing has constructed
    // them yet (TactilityRuntime.h).
    RunStaticConstructors();
    const int result = RunGame();
    RunStaticDestructors();
    return result;
}

#endif  // DEKI_TACTILITY_TARGET && !DEKI_EDITOR
