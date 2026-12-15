# VeloDesk 0.5.8-alpha

This release improves RDPT loss recovery, video-path stability, Android decoding recovery, Windows capture and encoder recovery, and server relay diagnostics. It includes Windows x64 and ARM64 desktop packages, Android 0.4.9, and Linux x86-64 and ARM64 relay-server binaries.

## Validation

- 13 native CTest cases, 26 Rust tests, Android unit tests, Go tests, and Windows UI-flow tests passed in the release build.
- Local UDP viewer tests delivered 306 frames with 5% simulated loss and no decoder errors. Relay-only tests delivered 414 frames with no decoder errors or path changes.
- A 4-second synthetic media-source interruption recovered without ending the viewer session.
- Windows ARM64 packages were cross-built and their executable architectures were checked. They have not yet been tested on physical ARM64 Windows hardware.
- Linux x86-64 and ARM64 server binaries are static builds. The ARM64 binary has not yet been run on ARM64 hardware.

These are local and simulated tests. They do not guarantee a particular image quality, frame rate, or recovery time on every public network.

## Known limitation

The current encoder may continue lowering resolution under sustained bandwidth pressure. This release does not provide a user-configurable minimum readable resolution, and automatic TURN-over-TCP fallback has not been proven to improve congested video. A quality-floor and transport-policy redesign remains separate work.

The Android APK is signed with the project's existing development signing key. It is suitable for manual installation and should not be described as a store-signed production release.
