# Run in 256 Colors

A Mac OS program that starts a game that needs 256 colours. Some games,
such as Pirates! Gold, quit with no message in thousands or millions of
colours. Run in 256 Colors sets the main screen to 256 colours, starts
the game, and sets the depth back when the game quits. For System 7 and
later.

- Install: copy `Run256.bin` (MacBinary) into the game's folder and give
  it a name. With hfsutils and the VM off:
  `hmount extra.img; hcopy -m Run256.bin ':Games:Pirates! Gold:Pirates! Gold (256 Colors)'; humount`.
- Double-click it: it starts the application named in its `'STR ' 128`
  resource from its own folder, `Pirates! Gold` by default (change it
  with ResEdit for another game). Or drop any application on it.
- Another depth: `'STR ' 129` holds the depth in bits, 8 by default.
  Air Traffic Controller 5.01, for example, needs 16 colours (4).
- It sets the depth back only if it is still 256 colours when the game
  quits.
- Build: `sh build.sh` (Docker, the Retro68 image). It writes
  `Run256.bin`, with its own icon (`icon256.r`, made by `mkicon.py`).
  `sh build.sh GAME.bin` gives it the icon of that application instead
  (in MacBinary, e.g. `hcopy -m ':Games:Pirates! Gold:Pirates! Gold' GAME.bin`).
  `-a NAME` sets the application, `-d BITS` the depth, `-o OUT.bin` the
  output file, e.g.
  `sh build.sh -a 'Air Traffic Controller 5.01' -d 4 -o ATC16.bin ATC.bin`.
