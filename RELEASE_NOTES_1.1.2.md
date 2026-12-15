# apeCsound 1.1.2

Csound 7 inside your DAW: AU, AUv3, VST3 and standalone. A maintenance release of 1.1.1, with crash fixes for hosts with several instances.

## Downloads

| System | File |
|---|---|
| macOS (AU, VST3, Standalone - universal, signed and notarized) | `apeCsound-1.1.2-macOS.pkg` |
| Windows x64 (VST3, Standalone) | `apeCsound-v1.1.2-windows-x64.zip` |
| Linux x64 (VST3, Standalone) | `apeCsound-v1.1.2-linux-x64.zip` |

iOS / iPadOS: from the App Store.

## What's new

**Fixes**
- iOS / AUM: opening a saved project with several apeCsound instances could crash the plug-in (and AUM with it). Csound is now always compiled on the main thread, also when the AUv3 host prepares the plug-in on a background thread.
- Csound no longer installs its own crash / signal handlers inside the host: a problem in one instance can no longer close the whole host without a crash report.

**Editor**
- Block comments (`/* */`) inside `<CsOptions>` are shown in red and struck through: Csound does not accept them there (use `;`).
- `endin` and `endop` go to column 0 (like `instr`) once, when you finish typing them; spaces and tabs you type afterwards are never removed.

Full list: [CHANGELOG.txt](CHANGELOG.txt)
