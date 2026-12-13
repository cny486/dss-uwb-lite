# H618 Backend Build Package

This directory contains the source code and build scripts needed to compile the
Linux ARM64 Backend locally on an H618 development board. Copy this whole
directory to the board.

- `src/`: backend source files.
- `include/`: backend shared headers.
- `headless_app/`: optional headless/cloud-agent source files.
- `linux/`: service units, runtime config, deployment and health scripts.

Common builds:

```bash
chmod +x ./*.sh ./linux/*.sh
./build_linux_arm64.sh Release ON
```

Expected outputs:

- `build-linux-arm64/bin/backend`
- `build-linux-arm64/bin/headless_app` (when built with `ON`)
