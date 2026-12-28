# SampleTap

Sample one Windows app, such as a browser, straight into Maschine, while Maschine plays through your normal Windows output. No virtual cables, no config files, and the rest of your PC keeps its sound.

SampleTap is an audio driver for Maschine standalone plus a small settings window.

## Install

1. Download `SampleTap-Setup.exe` from the [latest release](https://github.com/gcoulby/sample-tap/releases/latest) and run it. It isn't code-signed, so Windows may warn you: choose **More info**, then **Run anyway**.
2. In Maschine, open **Preferences > Audio**, choose **ASIO**, then **SampleTap**.
3. Play something in Microsoft Edge. In the Sampler's **Record** page, set the source to external stereo, input 1, and record.

Needs 64-bit Windows 11. Choose a different app, output, gain or buffer size in **SampleTap** from the Start menu.

## Good to know

- Every tab of the chosen browser is recorded, not just one.
- Discord's desktop app is never recorded. Discord in a browser tab would be.
- Keep input monitoring off in Maschine, or you'll hear the source twice.
- The settings window asks github.com for the latest version when it opens, and every six hours while it stays open. Nothing installs until you press **Update**.
- To remove it, use **Settings > Apps > Installed apps**.

## Build

Needs Visual Studio with the C++ desktop tools, and [Inno Setup 6.7](https://jrsoftware.org/isinfo.php) for the installer.

```
build.cmd
"C:\Program Files (x86)\Inno Setup 6\ISCC.exe" installer\SampleTap.iss
```

To release, change the version in `common/version.h` and push to `main`. GitHub Actions does the rest.

## Licence

[GPLv3](LICENSE). The headers in `asiosdk/` are from the Steinberg ASIO SDK, used under GPLv3. ASIO is a trademark and software of Steinberg Media Technologies GmbH.
