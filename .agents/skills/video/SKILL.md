---
name: video
description: >-
  Make a screencast or YouTube video of a LEMU guest with the lemu MCP
  record tool that looks made by a person, not a robot: plan the take,
  tidy and lay out the windows, move the mouse and type like a person,
  pace the shots, mark chapters and captions, check the result and
  re-take. Use whenever an agent records, re-records or edits a video,
  demo, tour, how-to or screencast of a guest, uses record start, or the
  user says a video looks robotic, too fast, or the windows are messy,
  even if they only say "record it" or "make a video".
---

# Videos that look made by a person

The `record` tool makes the video. With `human` (the default) the
input tools already move and type like a person. This skill is about
the rest: what a person does that a robot does not.

## 1. Before the take

- **Plan the shots.** Write a short list: each step, what it shows, its
  chapter title. Try the steps once without recording.
- **Move the mouse once,** then start. lemu then knows where the pointer
  is and never pushes it into a corner on the video.
- **Tidy the desktop.** Close windows and dialogs the video does not
  need. No error messages, no half-typed commands.
- **Lay out the windows** (see 3) before the take, or on camera, by hand.
- **Big text.** A video player often shows the screen at 850x480. Pick
  a screen size and fonts that stay readable there.

## 2. Act like a person

The tools add curves, uneven speed, overshoot and correction, tremor,
and pauses before clicks. Don't undo that with robot habits:

- **Never park the pointer on one spot.** Leave it where the last action
  left it. A person never goes back to a "home" pixel.
- **No fixed offsets.** Don't open a menu at a fixed point and then move
  by remembered offsets. Open it where the pointer is, take a
  screenshot, then go to the item.
- **One move to the target,** not many small `dx`/`dy` steps.
- **No fixed waits between moves.** The tools already pause before each
  move for a person's time. A fixed `delay-ms` on every step makes a
  beat a viewer sees.
- **Press-and-hold menus** (Motif, mwm, old Mac): `mouse-button` down,
  then move along the menu row to the item or the submenu, then down
  to the item, then up. While a button is held the tools keep each
  move close to the straight line, so the menu stays open; aim at the
  middle of the row. A submenu opens at once: wait for it with a short
  `then` (`stable-ms` 150 to 300, a different one each time), not the
  same long stop at every step.
- **Don't repeat a trip 40 times.** Show a menu trip once or twice;
  after that use the keyboard shortcut, or cut the repeats in the edit.
- **Look, then act.** After a screen change, let it show for about 1 s
  before the next action (a `then` wait, or a mark's `hold-ms`).
- **Use the keyboard where a person would:** Enter in dialogs, typing
  commands, shortcuts the user would know.
- **Mistakes are fine** if a person could make them: a click that misses
  and is corrected looks human. A crash or a wrong window does not.
- **Relative mice drift** on some guests: the guest loses part of the
  motion when it is busy, often over windows; others speed fast moves
  up. Natural moves look where the pointer is on the way and home in on
  the target, as a hand does; nothing hops. The first long moves of a
  take may overshoot while lemu learns the guest. With a button held
  (menus) a move ends with a short slide along the row where lemu looks;
  aim at the middle of a menu row, not at its edge. The first move after
  a click or a key looks too, as the guest may be busy. Run
  `pointer-locate` before the take, and when a click still misses. When
  it cannot find the pointer (a shape it does not know), find the
  pointer in a screenshot and give `pointer-locate` its x and y. Things
  that follow the pointer, such as the eyes of
  xeyes, can fool a look: keep targets away from them.

## 3. Window layout

People move and size windows so the screen looks tidy:

- **No overlap** of windows that matter. A window that covers another
  hides the action.
- **One main window,** about 2/3 of the screen; a second one in the
  other third. Keep the action near the middle.
- **Margins:** keep windows 20 to 40 px from the screen edges, and
  clear of icons and panels.
- **Same place every time** for the same kind of window, so the viewer
  knows where to look.
- **Size to the content:** a terminal 80x24 or bigger, an editor tall
  enough for the code; no empty half-screen windows.
- **Find the windows to the pixel** with `screen-layout`, if your lemu
  has it: it lists each window, whether windows overlap, what touches
  the screen edge, and the free areas of the desktop for the next one.
- **Move it like a person:** drag the title bar (`mouse-drag`), resize
  from the bottom-right corner. A window manager that shows an outline
  while dragging is fine.
- **Off camera:** if the guest can place windows itself (X
  `-geometry`, `.Xdefaults`, saved window positions), set that before
  the take.
- After the layout, check with `screen-layout` or a screenshot: nothing
  overlaps, nothing cut off at an edge.

## 4. Pacing

| Moment | How long |
|---|---|
| After a click, before the next move | 0.3 to 1 s |
| A new screen or window | about 1 s |
| A result to read (output, a dialog) | 2 to 3 s |
| A chapter's first shot | 2 s |
| A long wait (install, boot) | cut it: `freeze` or `skip-still-ms` |

Use `record` `mark` with `hold-ms` to linger on a result.

## 5. Record

1. `record` `start`: a `file` name, `freeze: true` (no gaps while you
   think), `skip-still-ms` for long waits. Leave `human` on.
2. `record` `mark` a `chapter` at each step, a `caption` for what the
   viewer must know.
3. `record` `stop`. Look at the contact sheet.

## 6. Check, then re-take

- Watch the video, or at least the contact sheet.
- **See the pointer's paths:** the JSON's `pointer` list has
  `[ms, x, y, seen]` each time the pointer moved. seen 1: lemu knew
  the place; 0: lemu's idea, corrected after each look, but it may be
  off by some pixels between looks. Plot it, or read it: paths
  must curve and differ; no straight lines, no star of lines from one
  spot, no stops at the same pixel. ffmpeg's `lagfun=decay=1` over the
  AVI shows the same in a picture, but windows that open and close
  fill it.
- Re-take a step that went wrong rather than leave it in.

## When the tools are the problem

A move that is still robotic, a click that misses, a wait that fails:
fix the tool with the `mcp-improve` skill, then re-take.
