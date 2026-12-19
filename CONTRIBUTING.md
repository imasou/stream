# Contributing to stream

Thank you for considering contributing to stream! This document outlines the contribution process.

## Getting Started

1. Fork the repository
2. Create a feature branch: `git checkout -b feature/your-feature`
3. Make your changes
4. Build and test: `make`, then `make check` in [glasses](../../../glasses)
   cloned next to this repository (its test suite covers both, under Xvfb)
5. Commit your changes: `git commit -m "Add your feature"`
6. Push to your fork: `git push origin feature/your-feature`
7. Open a pull request

## Coding Style

- C17, `-Wall -Wextra -Wpedantic` clean
- 4-space indentation; function braces on their own line, others on the same line
- Descriptive names; comment *why*, not *what*
- Keep all X work server-side and avoid round trips in the paint path

## Submitting Changes

- Keep pull requests focused on a single change
- Include a clear description of what the change does
- Reference any related issues
- Ensure the code compiles cleanly with `make`

## General-Purpose Design

stream is intentionally not tied to any window manager, desktop environment,
or interface. It composites all mapped windows using their real X11 geometry
and needs no WM → compositor protocol (`_STREAM_WM_TRANSACTION` is optional).
When contributing, keep stream WM-agnostic: avoid adding assumptions about
tiling, focus policy, stacking, or any particular WM's conventions.

## Reporting Issues

When reporting bugs, please include:

- Your operating system and version
- X server version (Xlibre or X.Org)
- GPU and Vulkan driver version
- Steps to reproduce the issue
- Any error messages from the terminal
- Which window manager or desktop environment you are using with stream

## License

By contributing, you agree that your contributions will be licensed under the GPLv3+ license.
