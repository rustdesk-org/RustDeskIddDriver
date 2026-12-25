# RustDeskIddDriver

This is a sample based on [Indirect Display Driver Sample](https://github.com/microsoft/Windows-driver-samples/tree/master/video/IndirectDisplay).

## Environment

Windows 10 version 1903 (build 18362) or later. SDR works with IddCx 1.4. HDR requires Windows with IddCx 1.10 and a driver built with HDR support.

## Steps

1. Extract the package and install its Microsoft Visual C++ Redistributable (`vc_redist.x64.exe` for x64). Both the controller and the driver host use the system runtime.
2. For a test-signed package, use a Windows driver test machine configured to load drivers signed by the supplied test certificate.
3. Run `RustDeskIddApp.exe` as administrator. Press `c` to create the software device and `i` to install or update its driver. Keep the controller open while using a handle-lifetime device. If installation reports `0xe0000247`, check the device-install section in `%SystemRoot%\inf\setupapi.dev.log` for the signing or staging error.

Use the controller and driver from the same package. If an earlier development build left a persistent software device, press `d` in that build's controller to remove it before switching to this package.

## Demo

If all are going right, you can see RustDeskIddDriver in your device manager.

## Display profiles

Create a profile once per monitor. Keep its generated `id` to reuse the Windows monitor identity after a disconnect. Connector numbers run from 0 to 3. If an older profile uses a higher number, assign it an unused connector in this range before applying it. Creating and validating a file work offline. To apply it, the installed driver and its software device must be active. When the interactive app creates a device with `c`, leave that window open and run the following commands in a second elevated terminal.

```powershell
.\RustDeskIddApp.exe profile init gaming.profile 0
.\RustDeskIddApp.exe profile validate gaming.profile
.\RustDeskIddApp.exe profile apply gaming.profile
```

An external program can write the same UTF-8 profile and pass its path to `profile apply`. Keep the generated `id` and `connector` when editing a monitor. The following settings require HDR capability and request a composited cursor.

```ini
enabled=1
hdr=1
cursor=0
mode=3840x2160@120
mode=2560x1440@144
mode=1920x1080@240
mode=1920x1080@60000/1001
```

- The first mode is preferred. Profiles support integer and fractional refresh rates. Offline validation accepts dimensions up to 16,384 pixels per axis.
- The driver generates the EDID from the profile modes. When the preferred timing exceeds the base block's range, it uses the first encodable profile mode there, or standard VGA if needed. Windows still receives the configured mode list in profile order. For HDR profiles, the CTA extension advertises HDR10.
- The default is `hdr=auto`, including when the field is omitted. The app requests HDR first. If the driver returns `ERROR_NOT_SUPPORTED`, the app reports the error and retries once in SDR on that adapter with the same monitor settings. Use `hdr=1` to require HDR capability or `hdr=0` to require SDR. On an HDR-capable monitor, turn on **Use HDR** in Windows Display settings to activate HDR output.
- The default is `cursor=1`, including when the field is omitted. A streaming client draws the hardware cursor using its reported position, shape, hotspot and visibility. If setup fails, video stays active and the cursor query reports the Windows error. Set `cursor=0` for clients that need the pointer in the video frames.
- Reapply the file after changing it or recreating the software device. Changing advertised modes or their order can briefly disconnect the monitor. Give each active monitor a unique ID.
- Set `enabled=0` and apply the file to disconnect its monitor. In the interactive menu, `a` tries the next connector in sequence and `A` lets you enter a connector number. Both commands print the profile path under `%LOCALAPPDATA%\RustDeskIddApp\<adapter-id-hash>\connector-N.profile`. Each adapter has its own directory. An existing profile at another path can be used with `profile apply FILE`. Use `m` to update a connector listed for this session and `b` to disconnect the last monitor this session added. Reconnecting the same monitor starts a new attachment.

## Render adapter and live output

```powershell
.\RustDeskIddApp.exe gpu list
.\RustDeskIddApp.exe adapter list
.\RustDeskIddApp.exe gpu set 0
.\RustDeskIddApp.exe gpu set auto
.\RustDeskIddApp.exe cursor 0
.\RustDeskIddApp.exe color 0
.\RustDeskIddApp.exe gpu set 0 --profile gaming.profile
.\RustDeskIddApp.exe cursor --profile gaming.profile
.\RustDeskIddApp.exe color --profile gaming.profile
.\RustDeskIddApp.exe modes gaming.profile
```

`modes PROFILE` uses the profile's connector and monitor ID to find its active Windows display target. It lists the resolutions and integer refresh rates Windows exposes for that target's desktop source. `gpu set` supplies an adapter-wide preference to Windows. Choose an index from the current `gpu list`, or use `auto` to clear the preference. Windows assigns the actual render adapter.

If D3D initialization fails on the selected GPU, the driver retries device creation on a worker thread. It clears the preference only if the retry confirms a missing, unsupported or failed GPU and every connected monitor has a mode within the common GPU limit. The driver logs the switch. Windows may briefly interrupt all virtual displays on this adapter and may select the same GPU again. Use `gpu set INDEX` to reselect a recovered GPU. To keep GPU changes manual, build the driver with `/p:DisableGpuRecovery=true`.

When one virtual adapter is present, live commands select it automatically. With multiple virtual adapters, copy an instance ID from `adapter list` and append `--adapter "INSTANCE_ID"` to the command. For example, use `profile apply gaming.profile --adapter "INSTANCE_ID"` or `color --profile gaming.profile --adapter "INSTANCE_ID"`. To select an adapter for the interactive monitor commands, start `RustDeskIddApp.exe --adapter "INSTANCE_ID"`. With `--adapter`, the menu disables `c`, `C` and `d` because they manage the default software device. It also disables `i` and `u` because driver installation, updates and removal affect the whole system. Start the controller without `--adapter` to use these keys.

On the selected adapter, `cursor N` and `color N` query connector N. Using `--profile FILE` also verifies the monitor ID. `color` reports frame and output color spaces and RGB bits per component. Capture applications can retrieve cursor pixels, SDR white level, HDR10 metadata and the Windows color transform through the control interface.

Include the resolutions and refresh rates you want to switch between in the monitor's profile. Windows can switch among those modes while the monitor stays connected. Changing the advertised mode list can reconnect the monitor so Windows reads its new description.

The target mode list contains the configured modes that fit the rendering GPU, in profile order. D3D feature levels 10.x, 9.3 and 9.1/9.2 allow 8,192, 4,096 and 2,048 pixels per axis respectively. Before Windows assigns a GPU, automatic selection uses the smallest limit among adapters whose D3D11 probes succeed. The driver logs probe errors for failed render adapters. If all probes fail, it returns an error. With `gpu set INDEX`, the driver checks the selected adapter directly. Applying a profile or selecting a GPU fails if it leaves a monitor with no usable mode. If Windows independently moves an active monitor to such a GPU, the driver withdraws that monitor. Reapply its profile with a supported mode or GPU to reconnect it.

If a replacement profile fails to connect, the driver tries to restore the previous monitor and its published modes. It rechecks the current preference and GPUs previously assigned or selected for that monitor. If their capabilities have changed, it restores the largest subset of published modes that a usable GPU can render. If no mode fits, the monitor stays disconnected and the request reports the restoration error.

To check SDR capture, display known sRGB patches on an `hdr=0` monitor and capture them with the streaming application. Compare the captured values against the expected output with identity calibration and with a known nonidentity calibration. Repeat with HDR enabled on a second monitor.

## View logs

You need a TraceView.exe(contained in WDK).

```
Launch TraceView.exe
        |
        v
       File
        |
        v
Create New Log Session
        |
        v
   Add Provider
        |
        v
    Select PDB Path
        |
        v
Ok --> Next --> Finish
```
