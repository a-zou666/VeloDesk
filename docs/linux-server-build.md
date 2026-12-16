# Linux signaling and TURN server packages

From the repository root on Windows, run:

```powershell
./tools/package-linux-server.ps1
```

The script runs the signaling service tests, then cross-compiles the Go service with `CGO_ENABLED=0` for Linux amd64 and arm64. It reads the server version from `apps/windows-rust/VERSION`, checks each output's 64-bit ELF machine type, creates a `.tar.gz` package containing the executable and dependency notices, and verifies the package hashes.

Outputs are written under `output/linux-server/`:

- `velodesk-server-linux-amd64` and `velodesk-server-linux-arm64`
- Versioned `.tar.gz` archives for both architectures
- `SHA256SUMS.txt`, covering the binaries and archives

The output directory is ignored by Git. To verify a binary on Linux, run `file velodesk-server` or inspect it with `readelf -h`. Verify downloaded artifacts with `sha256sum -c SHA256SUMS.txt` from the directory containing the manifest and files.

Re-running the script with the same source, Go toolchain, and dependencies recreates the same artifact set. Go toolchain and dependency versions therefore remain part of the build environment.
