"""Shared local writer mutex so concurrent sessions never collide on Steam."""

from contextlib import contextmanager

import win32api
import win32event

MUTEX = r"Local\StellarisHeadless"


@contextmanager
def exclusive(name=MUTEX):
    """A Win32 mutex is reentrant for the owning thread and auto-released on exit."""
    handle = win32event.CreateMutex(None, False, name)
    try:
        if win32event.WaitForSingleObject(handle, 0) != win32event.WAIT_OBJECT_0:
            raise RuntimeError(
                "Another stellaris-headless session is active. Inspect running Stellaris sessions before launching."
            )
        try:
            yield
        finally:
            win32event.ReleaseMutex(handle)
    finally:
        win32api.CloseHandle(handle)
