# VeloDesk 0.5.9-alpha

This update focuses on keeping a working media path stable and recovering from sustained stalls without repeatedly moving between routes.

## Changes

- RDPT path failover now waits for the active path to be quiet for about 1.5 seconds and requires valid media progress from the candidate. PING, PONG, stale feedback, and packet-loss estimates alone do not move the active route.
- Once a verified relay takes over, direct-path probes do not pull the session back and forth.
- Android switches its media path after an observed playback stall. Loss by itself does not trigger TCP, and a low but progressing frame rate is given time to continue.
- Windows and Android keep the current media connection while a replacement is negotiated. The viewer commits the candidate after a frame is presented. Candidate timeout or connection failure retires only the candidate.
- The Windows encoder has a configurable resolution floor. The default is a 1280-by-800 bounding box fitted to the source aspect ratio. Set `RDPPLUS_RDPT_MIN_RESOLUTION=widthxheight` to choose another bound.
- Android connection reports now include a bounded chronological media and network timeline.

## Validation

- The Windows native build completed and all 14 CTest cases passed.
- The complete Android unit-test suite passed.
- All 26 Windows Rust viewer tests passed, and the Windows release target passed `cargo check`.
- Windows host media activation and RDPT path tests use local loopback or synthetic input. They do not reproduce every mobile carrier or public-network condition.
- A deterministic receiver replay still showed roughly 330 ms P95 source-to-display latency and late frames during queue buildup. This release does not establish a 100-fold experience improvement or guarantee a particular end-to-end latency.

## Known limitations

- A resolution floor preserves pixel dimensions. It cannot guarantee subjective sharpness when the available bitrate is too low, and the encoder may reduce the delivered frame rate to avoid building a stale queue.
- The new handover flow has not been verified on the user's Android device under the reported shared-link video workload.
- The release APK uses the project's existing development signing key and is intended for manual installation.
- Linux desktop control and host applications are not available. Linux builds are relay-server binaries only.
