# Prototypes

The Python proofs of concept that came before the Qt app. Linux only, run as root with Suzerain open past the main menu.

- `probe.py` checks whether the game keeps its state under readable variable names in process memory.
- `cheat.py` finds every game variable held as a Lua number in the live Lua environment and lets you list, read and set
  them from a small command line (`sudo python3 cheat.py`, then `help`).

The app in `src/` replaced both; they are kept for reference. They were written for Suzerain 3.x and don't work on 4.0, which moved the variables into a MoonSharp Lua table (see "How it works" in the main README).
