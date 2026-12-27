"""Qt windows for the remote camera, built on client_api: a control window, a data window and a preview window.

From the repository root:
    python -m gui [--host ADDRESS]                  the control and data windows together
    python -m gui.control_window [--host ADDRESS]   commands and messages only
    python -m gui.data_window [--host ADDRESS]      frames only, e.g. on the machine that keeps the data
    python -m gui.preview_window [--host ADDRESS]   the live preview, on any machine
"""
