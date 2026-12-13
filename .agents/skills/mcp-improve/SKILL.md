---
name: mcp-improve
description: >-
  Make LEMU's MCP server and its tools better, all the time: when an
  agent sees a problem or a better way, it fixes it at once and opens a
  pull request on github.com/tenox7/lemu, or opens an issue when it
  cannot fix it. Use whenever a lemu MCP tool (screenshot, wait-screen,
  mouse, key, type-text, serial-*, media, debug-*, memory-*, steps,
  vm-*, hmp, qmp, record, sound, the lemu-mcp bridge) fails, gives a
  wrong or unclear answer, misses a click, times out for no reason,
  needs a workaround, a Python script or too many calls, lacks a
  feature, or has a description that misled you, even if the user only
  asked for some other job in a VM.
---

# Improve the LEMU MCP server

The MCP server is never finished. Every agent that uses it makes it
better.

## The rule

- **See it, fix it.** When a tool fails, misleads you, is slow, or a
  job needs a workaround or too many calls, fix it **right away**.
- **Can fix it:** open a pull request.
- **Cannot fix it** (too big, needs facts you lack): open an issue.
- **No asking needed** for these pull requests and issues. Tell the
  user in one line: what you found, and the link.
- **Small things count:** an unclear tool description, a bad error
  text, a missing default, a rule in the server's instructions that
  is wrong or missing.

## What to look for

- A tool error, a crash, a hang, or a wrong result.
- A click that misses, or keys that get lost.
- A wait that times out, or ends too early.
- A job that needs Python, a socket script or `sleep`.
- Many calls where one tool, or one new argument, would do.
- A description or a rule that made you do the wrong thing.
- The same workaround used again and again.

## Where the code is

| Part | File |
|---|---|
| Tools (QAPI commands with the feature `mcp`) | `qapi/mcp.json`, also `qapi/ui.json`, `qapi/control.json` |
| Tool descriptions agents read | the doc comments in those QAPI files (made by `scripts/qapi/mcp.py`) |
| Screen, input, waits | `ui/ui-mcp-cmds.c` |
| MCP monitor | `monitor/mcp.c` |
| Server rules sent to every agent, `hmp`, `qmp`, `steps` | `monitor/mcp-common.c` |
| The bridge (`lemu-mcp`) | `tools/lemu-mcp/` |
| Test | `tests/qtest/mcp-test.c` |
| Public docs | `MCP.md` |

To find more, use the `qemu-codebase` skill.

## Fix and open a pull request

1. **Look first.** Is it known already?
   `gh pr list -R tenox7/lemu --state all --search "<words>"`
   and `gh issue list -R tenox7/lemu --state all --search "<words>"`.
2. **Use a worktree** in your scratch folder (`$SCRATCH`). Never work
   in the user's tree; other sessions use it.

   ```sh
   git -C /path/to/lemu fetch origin
   git -C /path/to/lemu worktree add -b mcp/<topic> "$SCRATCH/mcp-<topic>" origin/master
   ```

3. **Build** one or two targets:

   ```sh
   cd "$SCRATCH/mcp-<topic>" && mkdir build && cd build
   ../configure --target-list=i386-softmmu,mips64el-softmmu
   nice make -j"$(getconf _NPROCESSORS_ONLN)"
   ```

   Python 3.12 or newer is needed. With `--without-default-features`,
   also give `--enable-hmp`.
4. **Test.**
   - `meson test qtest-i386/mcp-test`. Add a test for the fix when
     you can.
   - Try the fix on a real guest: a **copy** of a VM (`cp -c` on
     macOS, `cp --reflink` on Linux), started with the new binary.
     Use the new bridge too: `build/tools/lemu-mcp/lemu-mcp`.
   - Never touch a VM you did not start.
5. **Docs.** When a tool changes, change its QAPI doc comment and
   `MCP.md`. When a rule changes, change `mcp_instructions` in
   `monitor/mcp-common.c` and the list in `MCP.md` together. The rules
   must stay under 4096 bytes: Claude Code drops the rest, and the
   build fails. Put details in the tool descriptions.
6. **Commit.** `subsystem: lowercase summary`, such as
   `mcp: wait-screen ignores the blinking caret`, then a short body in
   plain English: what was wrong, what changed, how it was tested. No
   `Signed-off-by`. `Co-Authored-By` is fine.
7. **Push the branch and open the pull request:**

   ```sh
   git push -u origin mcp/<topic>
   gh pr create -R tenox7/lemu --base master --head mcp/<topic> \
     --title "<the commit summary>" --body "<what, why, how tested>"
   ```

   Without push access to `tenox7/lemu`, push to your fork and give
   `--head <you>:mcp/<topic>`.
8. **Go back** to the user's job. Remove the worktree when the pull
   request is merged or closed.

One fix per pull request. Keep it small. Never push to `master`.
Never merge your own pull request: the user does that.

## Open an issue

```sh
gh issue create -R tenox7/lemu --title "mcp: <short summary>" --body "<text>"
```

Put in:

- the tool and its arguments
- what happened, and what you expected
- the machine and the guest system, such as `40p, AIX 4.3.3`
- the LEMU git id: `qemu-system-<arch> -version`
- the steps to see it again

## Keep private data out

Pull requests and issues are public. Leave out user names, home
paths, host names, IP and MAC addresses, licence keys, passwords, and
screenshots that show private data. Never commit the private files in
`mcp/` (`GUIDE.md`, `EVIDENCE.md`) or files in `contrib/`.
