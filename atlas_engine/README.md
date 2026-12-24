# atlas-engine

Bambu Studio's core without its window: one program that reads JSON commands, one per line, and answers the same way.
It reads finished G-code for a 3D view, opens projects, runs Bambu Studio's own settings rules, slices and saves.

- Based on Bambu Studio 02.09.02.65 (`src/libslic3r`, and `ConfigManipulation.cpp` / `Tab.cpp` / `GUI_App.cpp`, which `gen.py` takes
  from the source tree unchanged at every build). Not made or approved by Bambu Lab.
- Licence: GNU Affero General Public License v3.0, as Bambu Studio itself; see `LICENSE` in the root of this repository. No warranty.
- `shim/` holds small stand-ins for the few window parts the settings rules touch. `stubs.cpp` replaces the web calls of the encrypted
  log files: this program has no network code of its own and writes no such logs.
- Post-processing scripts can't be set and are removed from files that are opened.
- Changed on 2026-12-24: first version.

Build: make Bambu Studio for Linux from this repository first, then `./build.sh <source tree> atlas-engine`.
Run: `atlas-engine <source tree>/resources`, then for example
`{"id":1,"op":"read","gcode":"plate_1.gcode","apv":"plate.apv"}`.
