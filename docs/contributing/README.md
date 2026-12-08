# Contributing Docs

This section is a lightweight contributor guide for CrossPoint on OnePage.
It is written for software developers who may be new to embedded development.

- [Getting Started](./getting-started.md) — build, flash, web pages, pre-PR checks
- [Architecture Overview](./architecture.md) — runtime, activities, reader pipeline, networking
- [Development Workflow](./development-workflow.md) — branch, checks, PR, review
- [Testing and Debugging](./testing-debugging.md) — host tests, serial logs, boot acceptance

If you are new, start with [Getting Started](./getting-started.md).

Before touching GPIO, SPI, I2C, audio or power, read
[Hardware and build facts](../hardware.md). The pin map there is the only
source of truth for this board.

The repository installs two agent skills under `.agents/skills/`:
`esp32-project-development` (hardware facts first, reproducible builds,
FreeRTOS/memory rules, CI and release gates) and `ui-ux-pro-max` (interface
review). They are guidance for humans and AI agents, not part of the firmware.
