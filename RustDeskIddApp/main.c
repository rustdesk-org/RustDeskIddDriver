#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <string.h>
#include <wchar.h>
#include <conio.h>
#include <tchar.h>

#include "./IddController.h"

#pragma comment(lib, "kernel32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "winspool.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "odbc32.lib")
#pragma comment(lib, "odbccp32.lib")
#pragma comment(lib, "swdevice.lib")
#pragma comment(lib, "Cfgmgr32.lib")
#pragma comment(lib, "Setupapi.lib")
#pragma comment(lib, "Newdev.lib")

typedef struct {
    SessionMonitor monitors[IDD_MAX_CONNECTORS];
    UINT count;
} MonitorSession;

static const SessionMonitor* FindSessionMonitor(const MonitorSession* session, UINT connector)
{
    for (UINT i = 0; i < session->count; ++i) {
        if (session->monitors[i].Display.ConnectorIndex == connector) return &session->monitors[i];
    }
    return NULL;
}

static BOOL RefreshSession(MonitorSession* session)
{
    if (!session->count) return TRUE;
    DEVINST node;
    const CONFIGRET status = CM_Locate_DevNodeW(&node, session->monitors[0].AdapterId, CM_LOCATE_DEVNODE_NORMAL);
    if (status == CR_SUCCESS) return TRUE;
    if (status != CR_NO_SUCH_DEVNODE) {
        fprintf(stderr, "Cannot check the session adapter (CONFIGRET 0x%lx)\n", status);
        return FALSE;
    }
    session->count = 0;
    fprintf(stderr, "The session adapter was removed. Its monitor records have been cleared.\n");
    return TRUE;
}

static void RecordSessionMonitor(MonitorSession* session, const SessionMonitor* previous, SessionMonitor added)
{
    if (previous) {
        const UINT index = (UINT)(previous - session->monitors);
        --session->count;
        memmove(&session->monitors[index], previous + 1, (session->count - index) * sizeof(*previous));
    }
    session->monitors[session->count++] = added;
}

static UINT ReadConnector(void)
{
    int ch;
    do { ch = getchar(); } while (isblank(ch));
    UINT connector = isdigit(ch) ? 0 : IDD_MAX_CONNECTORS;
    while (isdigit(ch)) {
        if (connector < IDD_MAX_CONNECTORS) connector = connector * 10 + (UINT)(ch - '0');
        ch = getchar();
    }
    while (ch != '\n' && ch != EOF) {
        if (!isspace(ch)) connector = IDD_MAX_CONNECTORS;
        ch = getchar();
    }
    if (connector < IDD_MAX_CONNECTORS) return connector;
    fprintf(stderr, "Enter a connector number from 0 to %u.\n", IDD_MAX_CONNECTORS - 1);
    return IDD_MAX_CONNECTORS;
}

static void AddSessionMonitor(MonitorSession* session, BOOL selectConnector, AdapterSelection adapter)
{
    UINT connector = 0;
    const SessionMonitor* previous = NULL;
    if (selectConnector) {
        printf("Enter the connector to add (0-%u)\n", IDD_MAX_CONNECTORS - 1);
        connector = ReadConnector();
        if (connector == IDD_MAX_CONNECTORS) return;
        previous = FindSessionMonitor(session, connector);
    }
    if (!previous && session->count == IDD_MAX_CONNECTORS) {
        fprintf(stderr, "All connectors are recorded in this session. Use 'A' to retry a specific connector.\n");
        return;
    }
    if (!selectConnector && session->count) {
        connector = session->monitors[session->count - 1].Display.ConnectorIndex;
        do {
            connector = (connector + 1) % IDD_MAX_CONNECTORS;
        } while (FindSessionMonitor(session, connector));
    }
    printf("Plug in monitor on connector %u\n", connector);
    SessionMonitor added;
    if (PlugInProfile(connector, adapter, &added)) {
        RecordSessionMonitor(session, previous, added);
        printf("Plug in monitor done\n");
    }
}

static int prompt_input(BOOL hasAdapterOption)
{
    printf("Press  key                  execute:\n");
    printf("       1. 'q'               1. quit\n");
    if (hasAdapterOption) {
        printf("       2-4. 'c', 'C', 'd'   Default device commands disabled with --adapter\n");
        printf("       5-6. 'i', 'u'        System-wide driver commands disabled with --adapter\n");
    } else {
        printf("       2. 'c'               2. create software device with lifetime \"SWDeviceLifetimeHandle\"\n");
        printf("       3. 'C'               3. create software device with lifetime \"SWDeviceLifetimeParentPresent\"\n");
        printf("       4. 'd'               4. destroy software device\n");
        printf("       5. 'i'               5. install or update driver\n");
        printf("       6. 'u'               6. uninstall driver\n");
    }
    printf("       7. 'a' / 'A'         7. plug in next monitor / choose connector\n");
    printf("       8. 'b'               8. plug out monitor\n");
    printf("       9. 'm'               9. update live monitor modes\n");

    for (;;) {
        const int key = _getch();
        if (!hasAdapterOption) return key;
        if (key == 'c' || key == 'C' || key == 'd')
            fputs("Restart without --adapter to manage the default software device.\n", stderr);
        else if (key == 'i' || key == 'u')
            fputs("Restart without --adapter to install, update or uninstall the system-wide driver.\n", stderr);
        else return key;
    }
}

int __cdecl wmain(int argc, wchar_t* argv[])
{
    const wchar_t* adapter = NULL;
    const BOOL hasAdapterOption = argc >= 3 && wcscmp(argv[argc - 2], L"--adapter") == 0;
    if ((argc > 1 && wcscmp(argv[argc - 1], L"--adapter") == 0) ||
        (hasAdapterOption && !argv[argc - 1][0])) {
        fputs("--adapter requires a device instance ID. Use adapter list to find it.\n", stderr);
        return EXIT_FAILURE;
    }
    if (hasAdapterOption) {
        adapter = argv[argc - 1];
        argc -= 2;
    }
    if (argc > 1) return RunDisplayCommand(argc, argv, adapter);
    SoftwareDevice device = {0};
    SW_DEVICE_LIFETIME lifetime = SWDeviceLifetimeHandle;

    MonitorSession session = {0};

    TCHAR exePath[1024] = { 0, };
    (void)GetModuleFileName(NULL, exePath, sizeof(exePath)/sizeof(exePath[0]) - 1);
    *_tcsrchr(exePath, _T('\\')) = _T('\0');
    PTCHAR infPath = _T("RustDeskIddDriver\\RustDeskIddDriver.inf");
    TCHAR infFullPath[1024] = { 0, };
    _sntprintf_s(infFullPath, sizeof(infFullPath) / sizeof(infFullPath[0]), _TRUNCATE, _T("%s\\%s"), exePath, infPath);

    int key;
    while ((key = prompt_input(hasAdapterOption)) != 'q') {
        BOOL rebootRequired = FALSE;
        const BOOL needsMonitor = key == 'b' || key == 'm';
        if ((needsMonitor || key == 'a' || key == 'A') && !RefreshSession(&session)) continue;
        if (needsMonitor && !session.count) {
            puts("No virtual monitors");
            continue;
        }
        switch (key)
        {
        case 'i':
            printf("Install or update driver begin\n");
            if (FALSE == InstallUpdate(infFullPath, &rebootRequired))
            {
                fprintf(stderr, "%s\n", GetLastMsg());
            }
            else
            {
                printf("Install or update driver done, reboot is %s required\n", (rebootRequired == TRUE ? "" : "not"));
            }
            break;
        case 'u':
            printf("Uninstall driver begin\n");
            if (FALSE == Uninstall(infFullPath, &rebootRequired))
            //if (FALSE == InstallUpdate(_T("D:\\projects\\windows\\IndirectDisplay\\x64\\Debug\\RustDeskIddDriver\\RustDeskIddDriver.inf"), &rebootRequired))
            {
                fprintf(stderr, "%s\n", GetLastMsg());
            }
            else
            {
                printf("Uninstall driver done, reboot is %s required\n", (rebootRequired == TRUE ? "" : "not"));
            }
            break;
        case 'c':
        case 'C':
            lifetime = key == 'c' ? SWDeviceLifetimeHandle : SWDeviceLifetimeParentPresent;
            printf("Create device begin\n");
            if (device.handle != NULL)
            {
                printf("Device created before\n");
                break;
            }
            if (!DeviceCreateWithLifetime(&lifetime, &device))
            {
                fprintf(stderr, "%s\n", GetLastMsg());
            }
            else
            {
                printf("Create device done\n");
            }
            break;
        case 'd':
            printf("Close device begin\n");
            if (!DeviceClose(&device)) {
                fprintf(stderr, "%s\n", GetLastMsg());
                break;
            }
            if (!device.instanceId[0]) {
                puts("No controller software device found");
                break;
            }
            if (session.count && CompareStringOrdinal(session.monitors[0].AdapterId, -1, device.instanceId, -1, TRUE) == CSTR_EQUAL)
                session.count = 0;
            printf("Close device done\n");
            break;
        case 'a':
        case 'A':
        {
            const wchar_t* requested = session.count ? session.monitors[0].AdapterId : adapter;
            const AdapterSelection selection = {requested, !requested && device.handle ? device.instanceId : NULL};
            AddSessionMonitor(&session, key == 'A', selection);
            break;
        }
        case 'b':
        {
            const SessionMonitor* last = &session.monitors[session.count - 1];
            printf("Plug out monitor on connector %u\n", last->Display.ConnectorIndex);
            DWORD disconnect = DisconnectProfile(last);
            if (disconnect == ERROR_SUCCESS) {
                --session.count;
                printf("Plug out monitor done\n");
            } else if (disconnect == ERROR_ALREADY_EXISTS) {
                --session.count;
                fprintf(stderr, "The session monitor was replaced. The current monitor stays connected.\n");
            } else {
                fprintf(stderr, "Disconnect failed (Win32 %lu)\n", disconnect);
            }
            break;
        }
        case 'm':
            printf("Choose one of these session connectors");
            for (UINT i = 0; i < session.count; ++i) printf(" %u", session.monitors[i].Display.ConnectorIndex);
            putchar('\n');
            UINT connector = ReadConnector();
            if (connector == IDD_MAX_CONNECTORS) break;
            const SessionMonitor* monitor = FindSessionMonitor(&session, connector);
            if (monitor) {
                printf("\nUpdating monitor modes on connector %u.\n", connector);
                UpdateProfileModes(monitor);
            } else {
                fprintf(stderr, "Connector %u is not in this session.\n", connector);
            }
            break;
        default:
            break;
        }

        printf("\n\n");
    }
    if (device.handle) SwDeviceClose(device.handle);
    return 0;
}
