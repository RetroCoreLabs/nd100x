# Working on nd100x

How the source is laid out, how to build it, how a release is made, and what is left to do.

## Project Goals

* Focus on ND-100 CPU and controllers.
  * The newer CPU's (ND-110 and ND-120) is mostly hardware/performance improvements, with some new opcodes to support SINTRAN and COBOL running with better performance.
  * Focus on getting these opcodes into this emulator has very low priority, as SINTRAN doesnt require an ND-110 or ND-120 CPU.
* Refactor, re-structure and modernize code so its easier to extend
* Multiple frontends and build targets
  * Native Linux, Windows and macOS builds
  * WebAssembly (WASM) Glass UI for running the emulator in the browser
  * RISC-V cross-compilation
  * DAP debugger integration for step-by-step debugging
* Planned
  * Ethernet device emulation
  * SCSI CD-ROM and floppy targets (the SCSI hard disk and streamer are implemented)

## Project Structure

The project is organized into several key components:

* `src/cpu/` - CPU emulation implementation
* `src/devices/` - Device emulation (I/O, peripherals)
* `src/machine/` - Machine state and main emulation loop
* `src/ndlib/` - Supporting library functions (loading BPUN and a.out formats++)
* `src/debugger/` - DAP Debugger supporting functionality
* `src/frontend/` - User interface and emulator frontend(s)
* `tools/` - Development and build tools
* `images/` - Norsk-Data SMD disk, floppy and BPUN files.
* `build/` - Build output directory

## Building

Full, per-platform build instructions live in **[docs/HOWTO_BUILD.md](HOWTO_BUILD.md)**:
what to install and how to build on Linux (Debian/Ubuntu, Fedora, Arch, Alpine),
macOS, the BSDs, Windows (w64devkit or MSYS2), WebAssembly and RISC-V, plus the
build options and a troubleshooting section.

Quick start on Ubuntu/Debian:

```bash
sudo apt install -y build-essential cmake git pkg-config libcurl4-openssl-dev libncurses-dev
git clone https://github.com/RetroCoreLabs/nd100x.git
cd nd100x && git submodule update --init --recursive
make release                      # build_release/bin/nd100x
build_release/bin/nd100x --version
```

Quick start on Windows: download [w64devkit](https://github.com/skeeto/w64devkit/releases)
2.7.0 or newer, extract it, set `W64DEVKIT` to the kit folder (or use the default
location named in `build.bat`), then run `build.bat release` from `cmd.exe` at the
repository root. The result is `build_release\bin\nd100x.exe`, which needs no DLLs:
downloads use WinHTTP and the MinGW runtime is linked in. Details, the MSYS2
alternative and the Windows limitations are in
[docs/HOWTO_BUILD.md, section 6](HOWTO_BUILD.md#6-windows).

## Updating Git submodules

Sometimes the submodules are updated and you need to manually refresh them

* git submodule update --init --recursive

## Releases (GitHub Actions)

Pre-built binaries for Linux, Windows, macOS, and RISC-V (Milk-V Duo) are produced automatically by `.github/workflows/build-release.yml`. The workflow runs on every push to `main` and on pull requests as a CI check, and publishes a GitHub Release whenever a tag matching `v*` is pushed.

| Artifact | Target | How it's built |
|----------|--------|----------------|
| `nd100x-linux-x64.tar.gz` | Linux x86_64 (glibc 2.35+) | `ubuntu-22.04`, apt-installed `build-essential cmake libcurl4-openssl-dev libncurses-dev`, `make release` |
| `nd100x-linux-arm64.tar.gz` | Linux aarch64 (glibc 2.35+) | `ubuntu-22.04-arm` (GitHub-hosted ARM runner), same toolchain as x64 |
| `nd100x-linux-riscv64.tar.gz` | RISC-V 64 Linux musl (Milk-V Duo, CV1800B/C906) | `ubuntu-22.04`, cross-compiled in the Docker image from `docker/riscv/Dockerfile` with Milk-V's `host-tools` toolchain (`riscv64-unknown-linux-musl-gcc`, `-march=rv64gc -mabi=lp64d`); tested under QEMU with `make riscv-test` |
| `nd100x-windows-x64.zip` | Windows 64-bit | `windows-latest`, MSYS2 MINGW64 (`mingw-w64-x86_64-gcc` + `ninja`), `make release` |
| `nd100x-macos-arm64.tar.gz` | macOS Apple Silicon | `macos-latest`, Homebrew cmake, `make release` |
| `SHA256SUMS.txt` | All of the above | `sha256sum` over every release artifact — verify with `sha256sum -c SHA256SUMS.txt` |

The Windows zip contains `nd100x.exe`, `README.md`, and `LICENSE`. The disk images are not in it: they are in the repository's `images/` folder. There are no DLLs: downloads use WinHTTP (a Windows system DLL) and the MinGW runtime is linked statically. The workflow's import check (`objdump -p nd100x.exe`) fails the build if the exe imports anything that is not a Windows system DLL.

The Linux and macOS tarballs bundle just the `nd100x` binary plus `README.md` and `LICENSE`. They link dynamically against `libcurl` and `libncurses`; on macOS both are part of the OS, on Linux install them via your distro's package manager (see [docs/HOWTO_BUILD.md](HOWTO_BUILD.md)).

### Cutting a release

Tag-driven, no manual button pressing:

```bash
git tag v1.0.10
git push origin v1.0.10
```

The tag push fans out to all build jobs in parallel (Linux x64/arm64, Windows x64, macOS arm64, and RISC-V Milk-V Duo). Once they finish, the `release` job downloads every artifact, repackages each one in its native format (`.zip` for Windows, `.tar.gz` for Linux/macOS/RISC-V), generates `SHA256SUMS.txt`, and publishes a GitHub Release with auto-generated release notes (commit log since the previous tag, contributor list, "What's Changed" links).

If a build job fails the release is **not** published — `needs: [build-linux, build-windows, build-macos, build-riscv]` blocks the publish step until every platform succeeds, and `fail_on_unmatched_files` aborts if any expected artifact is missing.

### Manual dispatch and CI runs

* **Push to `main`** — runs every build job as a CI check; no release is created.
* **Pull request to `main`** — same, plus `concurrency.cancel-in-progress: true` cancels superseded PR builds to save runner minutes.
* **`Actions → Build & Release → Run workflow`** (`workflow_dispatch`) — manual dry build, no release published.

## Known unfinished work

Every `TODO` and `FIXME` left in the source without an owner is catalogued in
the [TODO and FIXME inventory](TODO-INVENTORY.md) - 51 of them across 16
files, with the file, line, enclosing function and the comment itself, so each
can be judged on its own.

A separate, optional code-quality exercise measures the source against the
house C standard (BARR-C:2018 plus SEI CERT C). What is left of it, batched by
how much judgement each change needs, is written up in the
[cleanup handoff](CLEANUP-TODO.md), along with how to run the rule engine
and the validation gate. None of it is required to build or run the emulator -
it is there for whoever wants to improve the code quality.

## Multiple systems

The nd100x emulator has been compuiled and tested on multiple different systems.
For more information, read the [Tested systems](SYSTEMS.md) document
