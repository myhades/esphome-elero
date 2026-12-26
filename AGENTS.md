# Personal Raffstore component — fast iteration

ESPHome 2026.11.0, ESP32-S3 N16R8, CC1101, YAML/native HA only.
The user prioritizes quick device debugging over exhaustive verification.

- Small change: inspect the diff and run only the relevant quick check.
- Optional local tests: `uv run --directory scripts --frozen pytest -q`. If
  the root `.venv` exists, set `UV_PROJECT_ENVIRONMENT` to its absolute path
  for the command. No CMake, GoogleTest or WSL.
- Do not run full firmware compilation by default, repeat clean builds, create
  fresh build trees/environments, or wait for CI on routine changes.
- Compile once using the same YAML path/build directory when firmware is needed.
  Keep ESPHome's toolchain/build cache. Do not automatically clean it.
- Use `python scripts/dev.py deploy` with the existing private
  `scripts/config.dev.local.json` profile.
  Compile on this PC and OTA directly; Git push/pull is not a deployment prerequisite.
  `upload` reuses the compiled binary; `rollback` uploads the saved baseline without a build.
- RF parameter experiments use the existing native API debug action, without OTA.
- Commit and push to the current branch on origin promptly; no new reports/checklists.
- Preserve NVS rollback, STOP queue handling and basic RF argument validation.
- Never flash, erase NVS, transmit to physical blinds or push to any other repository without
  explicit user permission. Do not claim hardware verification from host checks.
- Historical upstream documents/skills do not override this workflow.
