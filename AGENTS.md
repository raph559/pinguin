# Notes for agents working on Pinguin

## Commit messages

Every commit subject follows Conventional Commits: `type(scope): summary`.

- Types: `feat`, `fix`, `perf`, `refactor`, `test`, `docs`, `build`, `chore`.
- The scope names the area: for example `jit`, `mm`, `fs`, `net`, `proc`, `signal`, `threads`, `fex`, `x11`, `vulkan`,
  `gl`, `kosmickrisp`, `zink`, `mesa`, `audio`, `gamepad`, `screen`, `session`, `steam`, `guest`, `ios`, `tools`. It can
  be left out for changes across the tree.
- The summary is lowercase and imperative, with no final period, and the whole subject is at most 72 characters.
- Details go in the body, after a blank line: what changed, why, and what was measured or tested.

Example:

```
fix(steam): keep a game running until its session is empty

A wrapper script could end while the program it started went on ...
```

## Tests before and after a push

- Before a push: build, run the new or changed tests, and the suites of the area you touched in phone mode, for example
  `python3 tests/matrix.py phone x86` for FEX and x87, `phone gl vk` for OpenGL and Vulkan, `phone x11` for the screen,
  `phone devices` for controllers and sound. Do not wait for anyone else's matrix.
- After a push, run the whole matrix (`python3 tests/matrix.py`) once per batch, in the background, and fix what fails
  in the next push. Before a release, run it with `--release`, which adds the long tests kept for releases.
