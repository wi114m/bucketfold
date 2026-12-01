# Bucketfold

**Any S3-compatible bucket as a native folder in Windows Explorer**, the way OneDrive works: files
appear instantly as placeholders, download when you open them, upload when you save them, and
show their sync state right in Explorer. Works with **Backblaze B2, Cloudflare R2, MinIO, Wasabi,
AWS S3** and anything else that speaks the S3 API.

Built directly on the Windows **Cloud Files API** (the same platform feature OneDrive uses) and
**WinHTTP**: no kernel driver, no WinFsp, no AWS SDK. Two small self-contained executables.

<p align="center">
  <img src="docs/images/settings.png" alt="Bucketfold settings: one profile per bucket" width="440">
  <img src="docs/images/add-bucket.png" alt="Adding a Backblaze B2 bucket" width="380">
</p>

> **Status: 0.1.0, early.** It works end to end and is covered by unit and integration tests, but
> it is young software: keep a backup of anything important (bucket versioning is a good idea).

## Features

- **Files on demand.** Folders are listed lazily (only what you open), files download on first
  open with a progress bar in Explorer, and stay available offline afterwards.
- **Two-way sync.** New and edited files upload automatically (multipart for files over 8 MB);
  renames and deletes are mirrored to the bucket.
- **Explorer integration.** A folder per bucket in the navigation pane with its own icon, status
  icons (cloud, downloaded, syncing), **Always keep on this device** and **Free up space**.
- **Conflict-safe.** If a file changed in the bucket while you edited it, nothing is overwritten:
  your version is kept next to it as `name (conflict YYYY-MM-DD).ext`.
- **Offline-tolerant.** Changes are queued (in SQLite) and sent when the connection returns, even
  after a restart. Retries back off exponentially and restart immediately on a network change.
- **Bucket trash.** Deleted files go to a hidden `.bucketfold-trash/` folder in the bucket for 30
  days (configurable) instead of being destroyed.
- **Several buckets at once**, each with its own folder, account and settings.
- **Keys only in Windows Credential Manager**, never in files, logs or command lines.
- **Tray app** with sync state, pause, "sync now" and a settings window.

## How it compares

|                          | Bucketfold | rclone mount | Mountain Duck |
|--------------------------|------------|--------------|---------------|
| How files appear         | Native Explorer cloud folder (Cloud Files API), like OneDrive | A drive or folder served through WinFsp (FUSE for Windows) | Mounted storage with online/offline options (see its docs) |
| Needs a separate file-system driver | No (the Cloud Files API is part of Windows 10 1809+) | Yes, WinFsp | See its docs |
| Explorer cloud states, "Free up space", "Always keep on this device" | Yes, native | No | See its docs |
| Backends                 | S3-compatible only | 70+ (S3, Google Drive, SFTP, ...) | Many protocols (S3, SFTP, WebDAV, ...) |
| License / price          | MIT, free  | MIT, free    | Commercial |

In short: **rclone** is the Swiss army knife (many backends, scripting, a mount that behaves like a
drive, with caching controlled by `--vfs-cache-mode`); **Mountain Duck** is a commercial client
from the makers of Cyberduck for many protocols. **Bucketfold** does one thing: it makes an S3
bucket behave like OneDrive does in Explorer, with no extra driver and no cost. (Only what we
could verify is listed for the other tools; check their documentation for details.)

## Install

1. Download `Bucketfold-<version>-win-x64.zip` from the [Releases](../../releases) page and unpack it.
2. Right-click `install.ps1` → **Run with PowerShell** (or run
   `powershell -ExecutionPolicy Bypass -File install.ps1`). Options: `-Autostart` (start at
   sign-in), `-AddToPath` (use `bucketfold` from any terminal).

The installer is per-user (no administrator rights): it copies the program to
`%LOCALAPPDATA%\Programs\Bucketfold`, adds a Start menu shortcut and an entry in
**Settings → Apps**, and starts Bucketfold. Look for the icon next to the clock, right-click →
**Settings...** → **Add...**.

Requirements: Windows 10 version 1809 or later, or Windows 11, on an NTFS drive.

**Uninstall** from Settings → Apps → Bucketfold. It removes the folder registrations from
Explorer and asks whether to also delete the stored keys and settings. Nothing in your buckets is
deleted; your local folders stay (files in them that were never downloaded cannot be opened
without Bucketfold).

## Connecting a bucket

In the tray app: **Settings → Add...**, fill in the fields, **Test connection**, **Save**. The
folder appears at `%USERPROFILE%\Bucketfold - <name>` and in Explorer's navigation pane.

Or from a terminal (the secret key is asked for and not echoed):

```bat
bucketfold profile add "Photos" --endpoint https://s3.eu-central-003.backblazeb2.com --region eu-central-003 --bucket my-photos
```

### Backblaze B2

1. B2 web console → **Application Keys** → **Add a New Application Key**, limited to your bucket,
   with read and write access.
2. **Endpoint**: the bucket's *Endpoint* shown on the Buckets page, with `https://`, for example
   `https://s3.eu-central-003.backblazeb2.com`.
3. **Region**: the middle part of the endpoint, here `eu-central-003`.
4. **Access key ID** = *keyID*, **Secret access key** = *applicationKey* (shown only once).
5. Path-style: on (default).

### Cloudflare R2

1. Cloudflare dashboard → **R2** → **Manage R2 API Tokens** → **Create API token** with
   *Object Read & Write* for your bucket.
2. **Endpoint**: `https://<ACCOUNT_ID>.r2.cloudflarestorage.com` (shown on the token page; use the
   jurisdiction-specific one if your bucket has one, e.g. `.eu.r2.cloudflarestorage.com`).
3. **Region**: `auto`.
4. **Access key ID** / **Secret access key**: the token's S3 credentials.
5. Path-style: on (default).

### MinIO (self-hosted)

1. **Endpoint**: your server, e.g. `http://localhost:9000` or `https://minio.example.com`. Use the
   API port (9000 by default), not the web console port.
2. **Region**: `us-east-1` unless you configured another one.
3. Keys: an access key created in the MinIO console (or the root user for testing).
4. Path-style: **on** (MinIO needs it unless it is set up for virtual-host buckets).

For a quick local MinIO with Docker Desktop: `docker compose -f scripts\docker-compose.minio.yml up -d`
(see the notes in that file: MinIO stopped publishing community images to Docker Hub in 2025).

### AWS S3

1. IAM → create a user (or role) with this policy, replacing `my-bucket`:

   ```json
   {
     "Version": "2012-10-17",
     "Statement": [
       { "Effect": "Allow", "Action": "s3:ListBucket", "Resource": "arn:aws:s3:::my-bucket" },
       { "Effect": "Allow",
         "Action": ["s3:GetObject", "s3:PutObject", "s3:DeleteObject", "s3:AbortMultipartUpload"],
         "Resource": "arn:aws:s3:::my-bucket/*" }
     ]
   }
   ```
2. **Endpoint**: `https://s3.<region>.amazonaws.com`, e.g. `https://s3.eu-west-1.amazonaws.com`.
3. **Region**: the bucket's region, e.g. `eu-west-1`.
4. Path-style: **off** (AWS prefers virtual-hosted addressing). Exception: bucket names that contain
   dots need path-style, because `my.bucket.s3.amazonaws.com` does not match AWS's TLS certificate.

### Wasabi

**Endpoint** `https://s3.<region>.wasabisys.com` (e.g. `https://s3.eu-central-1.wasabisys.com`),
**Region** the same `<region>`, an access key from the Wasabi console, path-style on.

### Recommended bucket settings

- A lifecycle rule **"abort incomplete multipart uploads after 1 day"**: Bucketfold aborts failed
  uploads itself, but not if the PC loses power mid-upload, and leftover parts are billed.
- **Versioning**, if your provider offers it, as a second safety net besides the Bucketfold trash.

## Using it

- **Open a file**: it downloads (a progress bar shows for large files) and stays local.
- **Always keep on this device** (right-click): downloads now and keeps it. On a folder:
  everything in it, including subfolders you never opened, and files added later.
- **Free up space** (right-click): removes the local copy; it stays in the bucket and downloads
  again when opened. A file with changes not yet uploaded is freed after the upload.
- **Tray icon**: up to date / syncing / paused / a problem (hover for details). The menu opens
  folders, syncs now, pauses syncing (changes wait; opening files still works), opens the log
  and the settings.

## How sync works

- Every remote action (upload, delete, rename, new folder) goes into a queue in
  `%LOCALAPPDATA%\Bucketfold\state\<profile>.db` and runs in order. Local operations never wait
  for the network: offline you can keep saving, deleting and renaming; the changes are sent when
  the connection returns. The queue survives closing the app.
- **Conflicts.** Before uploading an edited file Bucketfold checks whether the bucket copy changed
  since the version you started from (ETag, or LastModified). If it did, the bucket copy is not
  overwritten: your version is saved next to it as `name (conflict YYYY-MM-DD).ext` and the
  original name shows the bucket version again. Identical content (same MD5) is not a conflict.
- **Folders.** S3 has no folders; an empty folder is kept as a zero-byte `name/` object. Renaming
  a folder copies every object in it on the server and deletes the originals.
- **Names.** Objects whose names Windows cannot represent (`a:b`, `CON`, trailing dots, names that
  differ only in letter case) are skipped and logged, never renamed.
- **Trash.** Deleting moves objects to `.bucketfold-trash/<UTC time>/<original path>` (hidden in
  Explorer); entries older than the profile's trash period (default 30 days) are purged when the
  folder starts. To restore, copy the object back out with any S3 tool.

Files: settings in `%APPDATA%\Bucketfold\config.json` (no secrets); logs
(`logs\bucketfold.log`) and sync state in `%LOCALAPPDATA%\Bucketfold\`; keys in Credential
Manager as `Bucketfold/<profile id>`.

## Known limitations

- **Changes made in the bucket by other devices are not picked up in folders that are already
  open** (new and deleted files appear after the folder is listed again; a changed file is
  refreshed when it is opened). Periodic re-listing is planned.
- Renaming or moving is a server-side copy per object (S3 has no rename), so renaming a folder with
  many objects takes a while. Renaming a single file over 5 GB fails: CopyObject is limited to
  5 GB and multipart copy is not implemented yet.
- One process serves the folders at a time: run either the tray app or `bucketfold run`.
- No encryption on top of what the server provides; use a provider with server-side encryption
  or a bucket you trust.

## Command line

`bucketfold.exe` does everything the tray app does, plus diagnostics:

```bat
bucketfold profile add <name> --endpoint <url> --bucket <bucket> [--region r] [--path-style 0|1] [--trash-days n] [--folder path]
bucketfold profile list | keys <name> | remove <name>
bucketfold run                                 & rem serve all profiles until Ctrl+C
bucketfold ls   [--profile <name>] [-r] [prefix]
bucketfold head [--profile <name>] <key>
bucketfold get  [--profile <name>] <key> <file> [offset [length]]
bucketfold mount --demo                        & rem try it without a bucket (in-memory sample files)
bucketfold uninstall [--purge]
```

`BF_LOG=debug` gives a detailed log; `BF_CONFIG=<file>` uses another settings file.

### Demo mode

`bucketfold mount --demo` serves `%USERPROFILE%\Bucketfold - Demo` from sample files in memory
(nested folders, 1,500 files in one folder, Unicode names, a 32 MB file served at 8 MB/s), writes
the "bucket" contents to `%TEMP%\bucketfold-demo-store.txt` after every change, and offers test
controls in `%TEMP%\bucketfold-demo\`: create a file named `offline` to cut the "network", or
write an object key (e.g. `Documents/notes.md`) into `edit.txt` to change it "on the server".

## Building

Requirements: Windows 10 1809+ or 11, Git, Visual Studio 2022 with **Desktop development with C++**.

```bat
git clone --recursive <repository URL>
```

Open `Bucketfold.sln`, pick `Debug | x64`, press **F5**. The first build bootstraps vcpkg (the
`external/vcpkg` submodule) and compiles the dependencies (nlohmann/json, SQLite, GoogleTest),
which takes a few minutes. From a Developer Command Prompt:

```bat
msbuild Bucketfold.sln /m /p:Configuration=Release /p:Platform=x64
build\x64\Release\BucketfoldTests.exe
powershell -ExecutionPolicy Bypass -File scripts\package.ps1     & rem -> dist\Bucketfold-<version>-win-x64.zip
```

Executables are linked with the static C runtime, so they need no Visual C++ Redistributable.

### Tests

- **Unit tests** (`Tests/`, GoogleTest): SigV4 against AWS's published examples, XML parsing,
  conflict rules, the queue and state database, configuration, Credential Manager, the S3 client
  against a fake transport.
- **Integration tests** (`Tests/integration_test.cpp`) against a real S3 server over HTTP, skipped
  unless `BF_IT_ENDPOINT` is set:

  ```powershell
  scripts\integration-tests.ps1                 # moto in a local Python venv (also what CI uses)
  scripts\integration-tests.ps1 -Server minio   # MinIO with Docker Desktop
  scripts\integration-tests.ps1 -Server external -Endpoint https://... -AccessKey ... -SecretKey ...
  ```

  CI uses [moto](https://github.com/getmoto/moto) because GitHub's Windows runners cannot run
  Linux containers (and MinIO no longer publishes images to Docker Hub). moto does not verify
  request signatures; that test is skipped there and covered by the SigV4 unit tests and MinIO.

GitHub Actions builds and runs both on every push (`.github/workflows/build.yml`); pushing a tag
`v<version>` builds, tests and publishes a release (`.github/workflows/release.yml`).

## Repository layout

| Path                | Purpose |
|---------------------|---------|
| `Tray/`             | `BucketfoldTray.exe`: tray icon, settings window |
| `Bucketfold/`       | `bucketfold.exe`: command-line tool |
| `src/storage/`      | `IStorageProvider`; S3 client (WinHTTP, SigV4 via BCrypt, XmlLite); in-memory provider |
| `src/core/cfapi/`   | Cloud Files API: sync root registration, placeholders, hydration, change tracking, pinning |
| `src/sync/`         | Operation queue and state DB (SQLite), retries, conflict rules, folder moves, trash |
| `src/config/`       | Profiles (JSON) and keys (Credential Manager) |
| `src/core/`         | `MountManager` (one sync root per profile), storage factory |
| `src/common/`       | Result/Error, strings, time, logging |
| `Tests/`            | Unit and integration tests |
| `scripts/`          | Integration test runner, packaging, installer, uninstaller, MinIO compose file |
| `tools/`            | Icon generator |
| `external/vcpkg`    | vcpkg (git submodule, pinned to the manifest baseline) |

The Cloud Files layer only talks to `IStorageProvider`, so another backend (WebDAV, SFTP, ...)
would be a new implementation of that interface.

<p align="center"><img src="docs/images/tray-states.png" alt="Tray icon states: up to date, syncing, paused, problem" width="288"></p>

## License

© 2026 William Adler. All rights reserved.
[MIT](LICENSE)
