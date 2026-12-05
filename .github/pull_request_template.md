## What and why

<!-- A short description of the change, and the issue it relates to. If it is a parity change, say which behaviour of the Windows Task Manager or Mission Center it follows. -->

## Checks

- [ ] `build/build-env.sh build/check.sh` passes (both phases: the gates, then the Rust and C++ builds, the tests and qmllint)
- [ ] Docs updated in the same change if users or contributors see a difference (README, CONTRIBUTING, architecture overview, SECURITY.md, TODO.md)
- [ ] A change to `helper/` or to the protocol follows the helper security rules of the architecture overview
- [ ] New asynchronous or UI tests passed 12 runs out of 12 under `build/stress.sh`
- [ ] New or changed visible behaviour matches the Windows Task Manager or Mission Center where Linux allows it (or is plain KDE chrome, and says so)
- [ ] I tried it in the running app (what I tried: …)
