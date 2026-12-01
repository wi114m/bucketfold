# Bucketfold

Mount any S3-compatible bucket (Backblaze B2, Cloudflare R2, MinIO, Wasabi, AWS S3) as a native
folder in Windows Explorer, the way OneDrive works: real placeholders, files on demand, sync status
icons and an entry in the navigation pane.

Built directly on the Windows **Cloud Files API** (`cfapi`) and **WinHTTP**, with no kernel driver,
no WinFsp and no AWS SDK.

> **Status:** early development (stage 0, skeleton only). Nothing usable yet.

## Building

Requirements: Windows 10 1809+ or Windows 11, Git, and Visual Studio 2022 with the
**Desktop development with C++** workload.

1. Clone with submodules (vcpkg lives in `external/vcpkg`):
   `git clone --recursive <repo-url>`
   (already cloned? run `git submodule update --init`)
2. Open `Bucketfold.sln`, pick `Debug | x64` and press **F5**.

The first build bootstraps vcpkg and compiles the dependencies (nlohmann/json, SQLite, GoogleTest),
which takes a few minutes. Later builds are fast. Unit tests are in the `BucketfoldTests`
project: right-click it → *Set as Startup Project* → **F5**, or use *Test Explorer*.

Command line (Developer Command Prompt):

```bat
msbuild Bucketfold.sln /m /p:Configuration=Debug /p:Platform=x64
build\x64\Debug\BucketfoldTests.exe
```

## Repository layout

| Path                | Purpose                                                        |
|---------------------|----------------------------------------------------------------|
| `Bucketfold/`       | The executable project (entry point)                           |
| `Tests/`            | Unit tests (GoogleTest)                                        |
| `src/`              | Shared source code, grouped by module (filled in later stages) |
| `props/Common.props`| C++ settings shared by all projects (C++20, warnings, defines)  |
| `Directory.Build.*` | Output folders and vcpkg integration                           |
| `vcpkg.json`        | Dependency manifest                                            |
| `external/vcpkg`    | vcpkg (git submodule, pinned to the manifest baseline)         |

## License

[MIT](LICENSE)
