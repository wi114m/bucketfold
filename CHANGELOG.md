# Changelog

## 0.1.0 (first release)

- S3-compatible buckets (Backblaze B2, Cloudflare R2, MinIO, Wasabi, AWS S3, ...) as native
  Explorer folders through the Windows Cloud Files API: lazy folder listing, files on demand with
  progress, navigation-pane entry, status icons.
- Two-way sync through a persistent operation queue: uploads (multipart over 8 MB), renames,
  deletes, new folders; works offline and catches up; exponential backoff, immediate retry on
  network changes.
- Conflict handling: nothing is overwritten; the local version is kept as
  `name (conflict YYYY-MM-DD).ext`.
- Bucket trash for deleted files (30 days by default).
- "Always keep on this device" and "Free up space".
- Several buckets at once; keys stored only in Windows Credential Manager.
- Tray app with sync state, pause, settings window and autostart; command-line tool.
- Per-user installer and uninstaller; self-contained executables (static C runtime).
- Unit tests (including AWS's SigV4 examples) and integration tests against a real S3 server.

Known limitations: server-side changes in folders that are already open are not picked up
automatically yet; renaming a single file over 5 GB is not supported.
