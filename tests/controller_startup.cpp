// Exercise the actual first profile request without opening a device or touching user files.
#include "../RustDeskIddApp/ProfileFile.h"
#include "../RustDeskIddApp/AdapterInstances.h"
#include <shlobj.h>
#include <cassert>
#include <sstream>

namespace {
struct Startup {
    const wchar_t* visible;
    CONFIGRET presence;
    bool queried = false;
    bool accessedProfile = false;
} startup;

CONFIGRET LocateCreated(DEVINST*, WCHAR* id, ULONG flags)
{
    assert(!wcscmp(id, L"adapter-A") && flags == CM_LOCATE_DEVNODE_NORMAL);
    startup.queried = true;
    return startup.presence;
}
} // namespace

namespace profiles {
static OpenedAdapter OpenVisible(const wchar_t* wanted)
{
    auto selected = SelectAdapter(wanted, [](auto visit) { visit(0, startup.visible); });
    return {Microsoft::WRL::Wrappers::FileHandle{}, std::move(selected.id)};
}
} // namespace profiles

// Stop even allowed requests at the first filesystem boundary.
#define OpenAdapter OpenVisible
#define CM_Locate_DevNodeW LocateCreated
#define SHGetKnownFolderPath(...) (startup.accessedProfile = true, E_ACCESSDENIED)
#include "../RustDeskIddApp/DisplayCommands.cpp"
#undef SHGetKnownFolderPath
#undef CM_Locate_DevNodeW
#undef OpenAdapter

extern "C" void CheckProfileStartup(AdapterSelection adapter)
{
    const auto attempt = [&](const wchar_t* visible, CONFIGRET presence) {
        startup = {visible, presence};
        SessionMonitor added{};
        std::ostringstream errors;
        auto* original = std::cerr.rdbuf(errors.rdbuf());
        const BOOL accepted = PlugInProfile(0, adapter, &added);
        std::cerr.rdbuf(original);
        assert(!accepted);
        return errors.str();
    };
    const auto mismatch = attempt(L"adapter-B", CR_SUCCESS);
    assert(startup.queried && !startup.accessedProfile);
    assert(mismatch.find("--adapter INSTANCE_ID") != std::string::npos);
    const auto failure = attempt(L"adapter-B", CR_FAILURE);
    assert(startup.queried && !startup.accessedProfile && failure.find("CONFIGRET") != std::string::npos);
    attempt(L"adapter-B", CR_NO_SUCH_DEVNODE);
    assert(startup.queried && startup.accessedProfile);
    attempt(L"ADAPTER-a", CR_SUCCESS);
    assert(!startup.queried && startup.accessedProfile);
}
