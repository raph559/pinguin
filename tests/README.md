# Tests

- `unit/`: C unit tests, `make check` (CONTRIBUTING.md).
- `test_native_*.py`: guest suites, run through pinguin-linux in a guest root. `matrix.py` runs them in `pc` mode and in
  `phone` mode (16 KiB pages); its docstring has the options.

pinguin-linux runs under qemu-user on an x86 host (`PINGUIN_QEMU`, set by `tools/host-toolchain.sh`) and directly on
an AArch64 host.

## CI

`.github/workflows/ci.yml` builds on x86 and runs the unit tests under qemu-user, with 4 KiB and 16 KiB pages, on
pushes and pull requests to main.

`.github/workflows/matrix.yml` runs `matrix.py` in both modes on GitHub's arm64 runners (`ubuntu-24.04-arm`), without
qemu, on every push to main and refactor/multiproc. It is not a required check: a red run does not block anything. A
newer push cancels the test jobs still running for the same branch.

- The suites are split into five groups, one job per group and mode (`.github/ci/plan.py`).
- FEX (`tools/fex/build-fex.sh`) and the release Mesa (`tools/mesa/build-mesa.sh --release`) are built on x86 runners,
  the guest root (`tools/guest-root`) on arm64. Each stays in the Actions cache until its scripts change, so a run
  after such a change takes longer.
- Steam's i386 runtime 4 and scout come from Valve's public images, pinned in `.github/ci/steam-runtimes.sh`.
- A job fails when anything a suite needs is missing (`.github/ci/prepare.sh`) and when a test is skipped for a reason
  not listed in `.github/ci/skips.py`. The job summary lists every skipped test with its reason.
- Skipped in CI: the FMOD Ex and Tomb Raider tests, which need the game's files (`PINGUIN_FMODEX`,
  `PINGUIN_TOMBRAIDER`).
- Each job keeps `build/matrix/*.log` and `runs.json` as an artifact for 5 days.

With `--release` (the long repeats kept for releases): Actions → Matrix → Run workflow, tick "release", or

```sh
gh workflow run matrix.yml -R raph559/pinguin --ref main -f release=true
```
