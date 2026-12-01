# Bucketfold

Mount any S3-compatible bucket (Backblaze B2, Cloudflare R2, MinIO, Wasabi, AWS S3) as a native
folder in Windows Explorer, the way OneDrive works: real placeholders, files on demand, sync status
icons and an entry in the navigation pane.

Built directly on the Windows **Cloud Files API** (`cfapi`) and **WinHTTP**, with no kernel driver,
no WinFsp and no AWS SDK.

> **Status:** early development (stage 6). Tray app with settings; several buckets at once, each
> its own folder; keys in Windows Credential Manager; two-way sync through a persistent queue
> that works offline; conflicts never overwrite anything; "Always keep on this device" and
> "Free up space". Not yet: an installer, and noticing changes made on the server to folders
> that are already open (a changed file is refreshed when it is opened).

## The tray app

`BucketfoldTray.exe` runs in the background and keeps every profile's folder working. Its
notification-area icon shows the state (up to date, syncing, paused, a problem); the menu opens
a folder, syncs now, pauses syncing (files still open; changes wait), opens the log and the
**Settings** window: add, edit and remove buckets (with a connection test), and "Start
Bucketfold when I sign in to Windows". Starting it again while it runs opens its settings.

In Explorer, right-click a file or folder:
- **Always keep on this device** downloads it now and keeps it local (a folder: everything in it,
  including subfolders never opened, and files added later).
- **Free up space** removes the local copy; it stays in the bucket and downloads again on open.
  A file with changes not yet uploaded is freed after the upload.

## Setting up from the command line

The tray's Settings window does the same as these commands.

Each bucket is a **profile**: one folder in Explorer (`%USERPROFILE%\Bucketfold - <name>`, also
in the navigation pane).

```bat
bucketfold profile add "Photos" --endpoint https://s3.eu-central-003.backblazeb2.com ^
    --region eu-central-003 --bucket my-photos
bucketfold profile list
bucketfold run
```

`profile add` asks for the access key ID and the secret key (the secret is not echoed), tests
them against the bucket and stores them in **Windows Credential Manager** as
`Bucketfold/<profile id>` (Control Panel → Credential Manager → Windows Credentials). Keys are
never written to the config file, never taken from the command line, and never logged.
`bucketfold profile keys <name>` replaces them; `bucketfold profile remove <name>` unregisters the
folder and deletes its keys (nothing is deleted from the bucket, and the local folder is left).

Options: `--region` (default `us-east-1`; Cloudflare R2: `auto`), `--path-style 0|1` (default 1),
`--trash-days N` (default 30, 0 = permanent deletes), `--folder <path>`, `--no-check`.
`--endpoint demo://` creates a profile backed by built-in sample files, no keys needed.

`bucketfold run` keeps all profiles available until you press Ctrl+C. Profiles are independent:
one with wrong keys or an unreachable server does not affect the others.

Files: settings in `%APPDATA%\Bucketfold\config.json` (or the file named by `BF_CONFIG`); logs and
sync state (per profile) in `%LOCALAPPDATA%\Bucketfold\`. Run either the tray app or
`bucketfold run`, not both: a folder can be served by one process at a time.

## How sync works

- Every remote action (upload, delete, rename, new folder) is written to a queue in
  `%LOCALAPPDATA%\Bucketfold\state\<name>.db` and run in order. Local operations never wait for
  the network: offline you can keep deleting, renaming and saving; changes are sent when the
  connection returns (retries back off from 1 s to 5 min and restart at once on a network
  change). The queue survives closing the app.
- **Conflicts.** Before uploading an edited file Bucketfold checks whether the server copy
  changed since the version you started from (ETag, or LastModified). If it did, the server copy
  is not overwritten: your version is saved next to it as `name (conflict YYYY-MM-DD).ext` and
  the original name shows the server version again. Identical content (same MD5) is not a conflict.
- Files over 8 MB are uploaded in 8 MB parts; a failed upload is aborted so no orphaned parts
  remain. (Add a lifecycle rule "abort incomplete multipart uploads" to the bucket anyway, in
  case the app is killed mid-upload.)
- Log: `%LOCALAPPDATA%\Bucketfold\logs\bucketfold.log` (rotated at 5 MB). `BF_LOG=debug` for detail.

## Deleted files: the bucket trash

Files that were never downloaded cannot go to the Windows Recycle Bin, so Bucketfold keeps its
own trash in the bucket. Deleting a file or folder moves it to

```
.bucketfold-trash/<UTC time of the delete>/<original path>
```

(hidden in Explorer). Entries older than 30 days are purged when the folder is mounted.
The profile option `--trash-days` changes the period; `--trash-days 0` turns the trash off and
deletes immediately.
To restore a file, copy it back out of `.bucketfold-trash/` with any S3 tool. Trashed objects
still count towards your storage until they are purged.

## Try it without a bucket

```bat
bucketfold mount --demo
```

This registers `%USERPROFILE%\Bucketfold - Demo` (also shown in Explorer's navigation pane) backed by
sample files held in memory: nested folders, 1,500 files in one folder, Unicode names, and a
32 MB file served at 8 MB/s so you can watch the download progress. Keep the window open while
using the folder; press Ctrl+C to stop. `bucketfold unmount --demo` removes the registration.
The demo "bucket" contents are written to `%TEMP%\bucketfold-demo-store.txt` after every change,
so you can see what your edits, renames and deletes did on the "server".

Demo test controls in `%TEMP%\bucketfold-demo\`:
- create a file named `offline` to cut the "network" (delete it to reconnect);
- write an object key (e.g. `Documents/notes.md`) into `edit.txt` to change that file on the
  "server", then edit it locally too to see a conflict.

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

## Looking at a bucket directly

```bat
bucketfold ls --profile Photos              & rem one folder level
bucketfold ls --profile Photos -r 2024/     & rem recursive
bucketfold head --profile Photos 2024/a.jpg
bucketfold get --profile Photos 2024/a.jpg a.jpg 0 1024
```

With a single profile `--profile` can be left out.

## Repository layout

| Path                | Purpose                                                        |
|---------------------|----------------------------------------------------------------|
| `Bucketfold/`       | `bucketfold.exe`, the command-line tool                        |
| `Tray/`             | `BucketfoldTray.exe`, the background app (tray icon, settings) |
| `Tests/`            | Unit tests (GoogleTest)                                        |
| `src/`              | `BucketfoldCore` static library: all logic, grouped by module  |
| `src/common/`       | Result/Error, UTF-8 strings, date/time                         |
| `src/storage/`      | `IStorageProvider`, S3 client (WinHTTP, SigV4 via BCrypt, XmlLite), in-memory provider |
| `src/core/cfapi/`   | Sync root registration, placeholders, hydration, change tracking (Cloud Files API) |
| `src/sync/`         | State DB + operation queue (SQLite), retries, conflict rules, folder move/delete, trash |
| `src/config/`       | Profiles (JSON config) and access keys (Windows Credential Manager) |
| `src/core/`         | `MountManager`: one sync root per profile                       |
| `tools/`            | Helper scripts (generates the app and tray icons)              |
| `props/Common.props`| C++ settings shared by all projects (C++20, warnings, defines)  |
| `Directory.Build.*` | Output folders and vcpkg integration                           |
| `vcpkg.json`        | Dependency manifest                                            |
| `external/vcpkg`    | vcpkg (git submodule, pinned to the manifest baseline)         |

## License

[MIT](LICENSE)
