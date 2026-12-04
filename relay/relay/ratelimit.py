"""Failure counting for the one secret a human types: the admin token.

/admin accepts RELAY_ADMIN_TOKEN from ``X-Admin-Token`` or from ``?token=``, so
on a host where the page is reachable through a proxy the token is guessable at
network speed. A client address that keeps failing is refused for the rest of
its window; a successful authentication clears its entry, and the loopback
operator is never counted.

The table is capped: a flood from many source addresses must not turn the
counter itself into a memory leak. Eviction is best-effort (it drops the least
recently failed address), which is the right trade for a data structure whose
only job is to slow guessing down.
"""

from __future__ import annotations

import time
from collections import deque


class FailureLimiter:
    def __init__(
        self,
        max_failures: int = 8,
        window_seconds: float = 300.0,
        max_clients: int = 4096,
    ) -> None:
        self.max_failures = max_failures
        self.window_seconds = window_seconds
        self.max_clients = max_clients
        self._failures: dict[str, deque[float]] = {}

    def _recent(self, key: str, now: float) -> deque[float] | None:
        recent = self._failures.get(key)
        if recent is None:
            return None
        cutoff = now - self.window_seconds
        while recent and recent[0] <= cutoff:
            recent.popleft()
        if not recent:
            self._failures.pop(key, None)
            return None
        return recent

    def blocked(self, key: str) -> bool:
        recent = self._recent(key, time.monotonic())
        return recent is not None and len(recent) >= self.max_failures

    def fail(self, key: str) -> bool:
        """Record one failed attempt. True when the key is now blocked."""
        now = time.monotonic()
        recent = self._recent(key, now) or deque()
        recent.append(now)
        self._failures[key] = recent
        while len(self._failures) > self.max_clients:
            victim = min(
                (candidate for candidate in self._failures if candidate != key),
                key=lambda candidate: self._failures[candidate][-1],
                default=None,
            )
            if victim is None:
                break
            self._failures.pop(victim, None)
        return len(recent) >= self.max_failures

    def clear(self, key: str) -> None:
        self._failures.pop(key, None)

    def reset(self) -> None:
        self._failures.clear()


admin_auth = FailureLimiter()
