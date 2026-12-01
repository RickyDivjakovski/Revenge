# Revenge

![Revenge project icon](assets/revenge-icon.png)

Revenge is an independent Windows x64 compatibility project for authorised game development applications. It is unaffiliated with Microsoft, Xbox and game publishers.

The Rust launcher inspects Portable Executable images, checks runtime eligibility and resolves dependencies before handing eligible applications to the Windows loader. Its development runtime can stage explicitly selected providers for an eligible application. Native providers use Direct3D 12 and DXGI for graphics and presentation, Windows memory services for compatible allocations, overlapped I/O for streaming, and an asynchronous XAudio2 playback worker. The source also includes a library for lowering a limited subset of GFX10.3 instruction blocks to HLSL.

## Build on Windows x64

Install a current stable Rust toolchain for `x86_64-pc-windows-msvc`, Visual Studio or Build Tools with **Desktop development with C++**, and the Windows SDK. The C++ providers also require CMake with support for the installed Visual Studio generator. [Rust MSVC prerequisites](https://rust-lang.github.io/rustup/installation/windows-msvc.html) · [Visual Studio downloads](https://visualstudio.microsoft.com/downloads/) · [CMake downloads](https://cmake.org/download/)

From the source directory in PowerShell, build the launcher and Rust provider libraries. Cargo obtains dependencies from crates.io using the included lockfile.

```powershell
cargo build --locked --release --bin revenge --examples
.\target\release\revenge.exe --inspect .\path-to-authorised-app.exe
```

The launcher is built at `target/release/revenge.exe`. Use `--startup-plan` for Windows startup diagnostics and `--play` to run an eligible Windows application. For an eligible development application linked against staged providers, use `--development-runtime <provider-directory> <executable-or-layout>`.

Build the desktop graphics implementation, audio playback library and shader-lowering library with CMake. These targets use the Windows SDK.

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
```

## Optional GDKX interfaces

The GDKX-facing device, storage, audio and texture-layout providers require an authorised Microsoft GDKX installation. Set `GDK_XBOX_INCLUDE` in the shell to that installation's `xbox/include` directory. This build expects the Scarlett headers from GDKX 261000. [Microsoft GDK development resources](https://learn.microsoft.com/en-us/gaming/gdk/docs/gdk-dev/development-downloads/access-resources)

```powershell
cmake -S . -B build-gdkx -A x64 "-DGDK_XBOX_INCLUDE=$env:GDK_XBOX_INCLUDE"
cmake --build build-gdkx --config Release
Copy-Item -LiteralPath .\target\release\examples\xmem.dll -Destination .\build-gdkx\providers\Release
```

The native provider DLLs are built under `build-gdkx/providers/Release`. The CMake build reads the SDK headers from your installation and links against the locally built Rust libraries. If you use a custom Cargo target directory, pass its path as `-DREVENGE_CARGO_TARGET=<path>` at configure time.

## Scope and licences

Revenge is under development. The supported execution path here is for eligible Windows applications. Original Scarlett executables require a compatible, authorised Game OS runtime and title context. These prerequisites and platform protections still apply.

SDKs and dependencies obtained separately are governed by their own licences. This source archive has no project-wide licence grant.
