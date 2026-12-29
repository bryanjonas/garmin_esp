# RunClub Bridge Connect IQ widget

This Forerunner 70 widget shows the runner's distance toward their weekly
RunClub goal. The full view has five elements: RunClub, Weekly Goal,
mileage and optional average pace target, distance and percent complete,
and a progress bar. A short sync message takes the progress line when the
result needs an update. It uses
RunClub's dark background, yellow title, and cyan or orange athlete accent.
The [simulator preview](screenshots/weekly-goal-preview.png) shows the layout.

The glance checks for an update only when opened, at most once in six hours.
Failed requests get the same cooldown. The full view follows the same limit;
Select forces a refresh. There is no timer, background job, or continuous BLE
connection initiated by the app. The last successful goal remains on the watch
when the bridge is connected to the other runner. Check the displayed week date
if the bridge has been offline.

Firmware v0.7.0 or newer is required. The app requests
`https://runclub.bridge.invalid/weekly-goal`; the bridge recognizes this
virtual address and queries RunClub using the configured hub URL and bearer
token. RunClub maps the bridge's persistent watch ID to one athlete and
returns only that athlete's weekly goal status. The token stays on the bridge
and never enters the watch app. The bridge must have Wi-Fi access to RunClub.
With firmware v0.7.1, the bridge refreshes the matching watch's goal when
RunClub finishes a FIT import. The app's Select button bypasses the bridge's
ten-minute goal cache to pick up parent goal edits immediately.

## Build

Install the Garmin Connect IQ SDK and download the **Forerunner 70** device
files with Garmin SDK Manager. The device files are separate from the SDK.
This repository's ignored `.local/connectiq-sdk` holds the SDK. The ignored
`.local/keys/connectiq-developer.der` holds the signing key. Keep a backup of
the key if you want to update an installed app with the same identity.

From the repository root:

```sh
connectiq/runclub-bridge/build.sh
```

The result is `dist/runclub-bridge-fr70.prg`. The Forerunner 70 uses MTP and
does not appear as a drive in macOS Finder. With the watch in **Watch Settings
→ System → Advanced → USB Mode → MTP**, install it from this Mac with:

```sh
brew install libmtp
connectiq/runclub-bridge/install-usb.sh
```

The script replaces only its own `RUNCLUB.PRG` in `GARMIN/Apps` and reads the
file back to verify it. Unplug the watch to activate the app, then open
**RunClub Bridge** from its app or glance list. The on-watch Connect IQ Store
may still ask for Garmin Connect; this signed developer PRG uses USB.

For layout iteration, run `connectiq/runclub-bridge/simulate.sh`. It compiles
an isolated simulator preview with sample 1.5 / 3.0 mi progress and an
8:00 min/mi average pace target, then launches the Forerunner 70 simulator.
Set `RUNCLUB_PREVIEW_PACE=any` to preview the shorter Any Pace variant. The
script never changes the production PRG. The
simulator's **File → Save Screen Capture** command saves a watch-screen PNG.

The weekly goal request and progress display were verified on a physical
Forerunner 70.

## Bridge-side installation

The bridge currently proxies app web requests but has no PRG upload command.
Current Gadgetbridge code installs a PRG with Garmin GFDI `CREATE_FILE`
type `255/17`, followed by `UPLOAD_REQUEST` and file chunks. It also has an
optional newer MLR transfer. Those flows show a route for future installation
over the BLE link; neither flow has been tested on this bridge.
The USB installer above provides repeatable app updates
while that protocol work is investigated.
