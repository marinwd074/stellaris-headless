"""Shared error type and precondition guard."""


class HeadlessError(RuntimeError):
    """Raised when an isolated headless session violates an invariant."""


def require(condition, message):
    if not condition:
        raise HeadlessError(message)
