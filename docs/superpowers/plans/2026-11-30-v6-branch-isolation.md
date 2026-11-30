# V6 Branch Isolation Implementation Plan

> **For agentic workers:** Use superpowers:executing-plans; verify each step before proceeding.

**Goal:** Keep the complete v6 C implementation on `v6-full-reference` and publish only simplified C targets from the maintained `v6-simplified-rust` checkout.

**Architecture:** Preserve the seven post-snapshot files byte for byte in the reference branch, without changing the original backup. Remove the old implementation and its consumers from the maintained checkout, keeping historical evidence and the current work in place.

**Tech Stack:** Git, CMake, Ninja, CTest, Python and Cargo.

**Spec:** The confirmed scope in the conversation: preserve the seven corrections, remove old sources/tests/SDK exports, preserve uncommitted work and operation records, validate build/install/regressions, do not push.

## Global constraints

- No history rewrite, no push, no worktree cleanup that discards user files, no board access.
- No changes to protocol packet definitions, C/Rust behavior or frozen audit hashes.
- Do not count a build with test targets disabled as evidence that the old SDK is absent; inspect the production graph and the installed consumer separately.

## Steps

- [x] Check the exact seven tracked paths, apply them to a clean checkout of `v6-full-reference`, run applicable tests and commit only those paths. Verify their tree entries match the source commit.
- [x] Add a release-surface regression that rejects old source directories, build/install targets and installed headers. Observe it reject the current mixed tree.
- [x] Remove old source, headers, tests and old-only tools; narrow the C umbrella, CMake and current test checks. Keep historical audit evidence distinct from live gates. Preserve current C/Rust, `.msg`, ROS 2 and ESP32 assets.
- [x] Configure, build and run the simplified default test suite, configure a tests-off install, build and run outside C/C++ consumers, verify absent old targets/headers, and run the Rust workspace regression. Record outcomes and limitations in the project log.
