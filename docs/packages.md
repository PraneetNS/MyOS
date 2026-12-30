# MyOS Package Manager (`mpkg`) & Ports

> **Verified against:** v0.10.0-103-gd0d5244 (d0d5244)

MyOS ships a minimal, security-hardened userland package manager (`mpkg`), static **OpenSSL 3.4.0** with the Mozilla root CA bundle (`/etc/ssl/certs/ca-bundle.crt`), and a declarative `ports/` repository builder (`tools/mkrepo`).

## 1. Security Model & Signing
- **Ed25519 Signatures**: Both the repository index (`INDEX.tsv` + `INDEX.tsv.sig`) and every package archive (`<name>-<ver>.tar.gz` + `.sig`) are signed with Ed25519 (`openssl pkeyutl -sign -rawin`) and verified by `mpkg` against `/etc/mpkg/keys/repo.pub` using OpenSSL 3.4.0 `EVP_DigestVerify`.
- **Keys**: each release is signed with a key of its own, made during the build and deleted after it. The disk image of a release trusts only that key, so packages of one release do not install on another. An online repository will need a lasting key.
- **Fail-Closed Verification**: Any missing signature, tampered index byte, tampered tarball byte, or per-file SHA-256 mismatch aborts before any file is committed.
- **Declarative Metadata Only**: Packages carry `manifest.conf` (`name`, `version`, `license`, `dep`, `file=PATH:MODE:SHA256`). Arbitrary post-install / pre-remove shell scripts are intentionally unsupported.
- **Kernel Capability Gate (`CAP_PKG_INSTALL`)**: Unconfined host processes may run `mpkg`; sandboxed agents are denied writes to `/var/lib/mpkg` and `/etc/mpkg` by the kernel unless explicitly granted `CAP_PKG_INSTALL` (`agentctl create <name> --pkg-install`). Verified by escape-matrix row `pkg_install without cap` and mutant `PKG_INSTALL` in `tools/mutation_check.sh`.
- **TLS & RTC Validity**: `ssltest` verifies OpenSSL 3.4.0 loads `/etc/ssl/certs/ca-bundle.crt` (112 root CAs), rejects expired certificates, and enforces RTC wall-clock sanity (`>= 2024-01-01` UTC, fail closed). `netd` continues using BearSSL for low-memory gateway mediation.

## 2. Atomic Staged Installs, Journal & Rollback
- **Staging & Journal**: `mpkg install` writes `BEGIN`, extracts into `/var/lib/mpkg/stage/<pkg>/`, verifies every file's SHA-256, logs `STAGED`, copies files atomically via `.mpkg.tmp` + `fsync()` + `rename()`, saves `/var/lib/mpkg/db.tsv` atomically, logs `DONE`, and deletes `/var/lib/mpkg/journal.log`.
- **Crash Recovery**: `mpkg doctor` (and every mutating command) detects any leftover `/var/lib/mpkg/journal.log`, cleans partial staging directories, unlinks uncommitted files not owned by `db.tsv`, and verifies every installed file's on-disk SHA-256.
- **20-Seed Fault-Injection Test (Session 29)**: `tools/test_session29.sh` runs 20 seeds injecting abrupt crashes (`_exit(99)`) at `after_stage`, `mid_commit`, and `pre_done`, confirming `mpkg doctor` recovers cleanly with `errors=0` on all 20/20 seeds.
- **Commands**: `mpkg search`, `mpkg info <pkg>`, `mpkg install <pkg>`, `mpkg upgrade <pkg>`, `mpkg remove <pkg>`, `mpkg autoremove`, `mpkg list`, `mpkg history`, `mpkg rollback`, `mpkg doctor`.

## 3. Ports Matrix (Honest Status)

| Port (`ports/<name>/recipe`) | Version | License | Status | Smoke-Tested Inside MyOS | Notes / Limits |
|:---|:---|:---|:---|:---|:---|
| `tree` | 1.0.0 | MIT | **Built & Signed** | Yes (Session 29) | Built from C source (`ports/tree/tree.c`), static musl |
| `hello-mpkg` | 1.0.0 | MIT | **Built & Signed** | Yes (Session 29) | Depends on `tree`; verifies dep resolution, reverse-dep block, and `autoremove` |
| `jq` | 1.7.1 | MIT | **Built & Signed** | Yes (Session 26 & 29) | Static musl (`jq -n '{"myos":"mpkg_ok"}'`) |
| `sqlite3` | 3.47.2 | Public-Domain | **Built & Signed** | Yes (Session 26) | Static musl CLI |
| `make` | 4.4.1 | GPL-3.0 | **Built & Signed** | Yes (Session 26) | GNU Make static musl |
| `git` | 2.47.1 | GPL-2.0 | **Built & Signed** | Yes (Session 26) | Static musl (`init`/`add`/`commit`/`log`/`diff`/`branch`) |
| `openssl` | 3.4.0 | Apache-2.0 | **Built & Signed** | Yes (Session 29) | Static musl CLI + `libssl.a`/`libcrypto.a` |
| `curl`, `vim`, `tmux`, `ripgrep` | — | — | **Cut from v0.10.0** | No | Deferred to keep release build & disk budget focused; `ports/` recipe format supports adding them cleanly |
| Remote HTTPS repo pull | — | — | **Local repo tested** | Local `/var/cache/mpkg/repo` verified | OpenSSL 3.4.0 TLS + CA bundle verified via `ssltest`; live internet HTTPS repo hosting deferred |
