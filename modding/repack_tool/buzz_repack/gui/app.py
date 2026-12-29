"""GUI entry point: ``buzz-repack-gui`` / ``python -m buzz_repack.gui.app``."""
from __future__ import annotations

import sys


def main(argv: list[str] | None = None) -> int:
    try:
        from PyQt6.QtWidgets import QApplication
    except ImportError:
        print("PyQt6 is required for the GUI. Install with: "
              "pip install 'buzz-repack-tool[gui]'", file=sys.stderr)
        return 1
    from .main_window import MainWindow

    app = QApplication(argv if argv is not None else sys.argv)
    app.setApplicationName("Buzz! Repack Tool")
    win = MainWindow()
    win.show()
    return app.exec()


if __name__ == "__main__":
    sys.exit(main())
