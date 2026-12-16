# dmonitor

To run from source, install [uv](https://docs.astral.sh/uv/) and provide access
to the device debug socket and YAML register schemas.

```sh
cd src/dmonitor
uv sync
uv run python registers_widget.py --ypath /path/to/schemas --pipe /path/to/usdr_debug_pipe
```

To preview all bundled YAML schemas without a device:

```sh
uv run python registers_widget.py --fake
```

In both modes, schemas are loaded from `yamls/` beside the script when that
directory contains YAML files. Otherwise, they are loaded from
`/usr/share/usdr/schema/`. Pass `--ypath /path/to/schemas` to use another
directory. The socket path is `usdr_debug_pipe` in the current directory.
`uv sync` creates a local
`.venv` and installs PySide6 Essentials, pyqtgraph, and PyYAML into it.

The `usdr_registers` launcher looks for `registers_widget.py` in the current
directory first, then beside the launcher, then in the system installation
directories. It passes all command-line arguments to the selected script.
When `uv` is available, the launcher uses it to supply the Python dependencies;
otherwise, it uses `python3` and expects the dependencies to be installed there.

If you prefer pip, install the same dependencies with:

```sh
python3 -m pip install -r requirements.txt
python3 registers_widget.py --ypath /path/to/schemas --pipe /path/to/usdr_debug_pipe
```
