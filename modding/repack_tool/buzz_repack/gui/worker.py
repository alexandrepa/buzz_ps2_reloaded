"""Background worker so long Core operations never freeze the UI.

PyQt threading has two classic foot-guns this module avoids:

1. **Garbage collection** — if the ``Worker``/``QThread`` aren't kept alive by
   a strong Python reference, they're collected the moment the starting
   function returns and the thread silently does nothing. We attach the worker
   to the thread and register both with the parent until the thread finishes.
2. **Self-deadlock** — never call ``thread.wait()`` from a slot that runs in
   that same thread. We quit the thread from the worker's signals and let Qt
   tear it down with ``deleteLater``.
"""
from __future__ import annotations

from typing import Callable

from PyQt6.QtCore import QObject, QThread, pyqtSignal


class Worker(QObject):
    """Runs a callable in a thread, emitting progress/finished/failed."""

    progress = pyqtSignal(str)
    finished = pyqtSignal(object)
    failed = pyqtSignal(str)

    def __init__(self, fn: Callable, *args, **kwargs):
        super().__init__()
        self._fn = fn
        self._args = args
        self._kwargs = kwargs

    def run(self) -> None:
        try:
            # Pass our progress emitter if the callable accepts one.
            code = getattr(self._fn, "__code__", None)
            if code is not None and "progress" in code.co_varnames:
                self._kwargs.setdefault("progress", self.progress.emit)
            result = self._fn(*self._args, **self._kwargs)
            self.finished.emit(result)
        except Exception as exc:  # noqa: BLE001 - surfaced to the UI
            import traceback
            traceback.print_exc()
            self.failed.emit(str(exc))


def run_in_thread(parent, fn, *args, on_done=None, on_error=None,
                  on_progress=None, **kwargs):
    """Start ``fn`` on a QThread. Keeps strong refs on ``parent`` so neither
    the thread nor the worker is garbage-collected mid-run.
    """
    thread = QThread()
    worker = Worker(fn, *args, **kwargs)
    worker.moveToThread(thread)

    # Keep both alive on the parent until the thread is done.
    if not hasattr(parent, "_active_threads"):
        parent._active_threads = set()
    parent._active_threads.add((thread, worker))

    thread.started.connect(worker.run)
    if on_progress:
        worker.progress.connect(on_progress)
    if on_done:
        worker.finished.connect(on_done)
    if on_error:
        worker.failed.connect(on_error)

    # Teardown: quit the loop, then let Qt delete the objects, then drop refs.
    worker.finished.connect(thread.quit)
    worker.failed.connect(thread.quit)
    worker.finished.connect(worker.deleteLater)
    worker.failed.connect(worker.deleteLater)
    thread.finished.connect(thread.deleteLater)
    thread.finished.connect(
        lambda: parent._active_threads.discard((thread, worker)))

    thread.start()
    return thread, worker
