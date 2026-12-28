# SampleTap (working title)

A Windows ASIO driver with a settings UI. It lets Maschine play through a normal Windows output and sample one app's audio (Edge by default), with no virtual cables and no config files.

## The problem

Maschine standalone accepts one audio device. The user wants to use Maschine, sample from YouTube and keep using the PC normally. Voicemeeter, VB-Cable, FlexASIO, ASIO4ALL and Sonar routing were tried and rejected. Don't suggest them again.

## Requirements (in priority order)

1. Maschine standalone is the sampler. Record is pressed inside Maschine.
2. Zero friction: after one-time setup, sampling YouTube needs no routing changes.
3. Windows audio keeps working while Maschine is open. Discord, games and browser are never muted or taken over.
4. Discord never appears in recordings.
5. All settings are in a UI. The user never edits TOML, JSON, INI or the registry.

If a design choice breaks one of these, stop and say so before building it.

## Setup on the target PC

- Windows 11, 64-bit
- Maschine software with a Maschine Mikro MK3
- Turtle Beach Atlas Air (2.4 GHz wireless headset), main output
- Blue Snowball mic, used by Discord only
- SteelSeries Sonar for game/chat mix. Its virtual devices may run at 96 kHz, 8 channels
- VB-Cable may still be installed. Do not depend on it

## Design

### Driver (C++, x64, in-process COM DLL)

- Implements the ASIO driver interface: 2 inputs, 2 outputs.
- **Output:** WASAPI **shared mode only**, to a chosen playback device. Never use exclusive mode or kernel streaming.
- **Input:** WASAPI process loopback (`ActivateAudioInterfaceAsync`, `AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK`, include process tree). Start from Microsoft's ApplicationLoopback sample. Needs build 20348 or later.
- The chosen app keeps playing to its normal output. We only copy it.
- Alternative input mode: any recording device.
- The output device clock is the master. Resample input and compensate for drift.
- Convert between the device mix format and Maschine's rate and channels. A 96 kHz 8-channel device must work with a 48 kHz stereo project.
- `controlPanel()` opens the settings UI.
- If the target app is closed, supply silence and reattach when it starts. If the output device disappears, request an ASIO reset.

### Settings UI

A separate small desktop app, also in the Start menu. Pick the simplest toolkit that builds reliably on this PC and say why.

- Input: app (running apps with audio, Edge preselected) or recording device
- Output: playback device
- Buffer size
- Live input and output meters
- Plain-language status and errors, such as "Edge isn't running"

Changes apply without editing files, and without restarting Maschine where the host allows it.

## Safety rules

- The driver runs inside Maschine, so a crash takes Maschine with it. No exceptions across the COM boundary.
- No allocation, locks, file access or logging on the audio thread.
- Never change the Windows default device, any device's format, or Sonar's settings.
- Registering the driver needs admin. Ask before doing it and explain what it writes.
- Ship an installer and uninstaller from the first phase that registers anything. It must show in Installed apps and remove everything, including registry keys.

## Build phases

Finish each one and have the user test it before starting the next.

0. Check the toolchain (MSVC, Windows SDK, ASIO SDK). List what's missing and ask before installing.
1. **Make or break.** Driver appears in Maschine and plays through the chosen output, with a hard-coded device and silent input. Test: pads are audible, and YouTube and Discord still play. Record the measured latency.
2. Settings UI with device choice and meters.
3. Edge capture. Test: record a YouTube clip in Maschine while Discord is talking. Discord must be absent. Run for 30 minutes and check for clicks and drift.
4. Installer polish, device unplug handling, app restart handling.

Also write a tiny test host that loads the driver, so most debugging doesn't need Maschine.

If phase 1 fails or the pads feel too slow, say so plainly. Don't patch around it with more audio software.

## Known limits

- Capture covers every Edge tab, not only YouTube. Discord in a browser tab would be recorded, so use the desktop app.
- Keep input monitoring off in Maschine, or the source is heard twice.
- Latency is unlikely to beat WASAPI shared mode. However, it is the primary unit of analysis.

## Licensing

The ASIO SDK is dual licensed (Steinberg proprietary or GPLv3). Read the licence in the downloaded SDK before the first build. Personal use is the goal for now. "ASIO" is a Steinberg trademark, so keep it out of the product name.

## Working style

Plain British English. Be direct. Don't claim something works until it has been run. When the user has to test, give short numbered steps and say what they should see.
