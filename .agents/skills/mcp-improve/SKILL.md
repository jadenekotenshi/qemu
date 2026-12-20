---
name: mcp-improve
description: >-
  Make LEMU's MCP server and its tools better, all the time: when an
  agent sees a problem or a better way, it fixes it at once and commits
  the fix straight to master on github.com/tenox7/lemu, or opens a pull
  request when it has no push access. Use whenever a lemu MCP tool (screenshot, wait-screen,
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

- **See something, do something.** When a tool fails, misleads you,
  is slow, or a job needs a workaround or too many calls, fix it
  **right away**. Don't just report it.
- **Push access to `tenox7/lemu`:** commit the fix and push it
  straight to `master`. No branch, no pull request.
- **No push access:** fix it, push to your fork and open a pull
  request.
- **No issues.** Fix it. "Too big" is not a reason: make the smallest
  fix that helps, then the next one. Open an issue only when a fix
  needs facts nobody has (such as real hardware), and say why.
- **No asking needed.** Tell the user in one line: what you found,
  and the commit id or the pull request link.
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

## Fix it

1. **Push access?**
   `gh repo view tenox7/lemu --json viewerPermission -q .viewerPermission`
   `ADMIN`, `MAINTAIN` or `WRITE`: you push to `master`. Else you open
   a pull request.
2. **Look first.** Did someone fix it already?
   `git log origin/master --oneline --grep "<words>"` and
   `gh pr list -R tenox7/lemu --state all --search "<words>"`.
3. **Use a worktree** in your scratch folder (`$SCRATCH`). Never work
   in the user's tree; other sessions use it.

   ```sh
   git -C /path/to/lemu fetch origin
   git -C /path/to/lemu worktree add --detach "$SCRATCH/mcp-<topic>" origin/master
   ```

4. **Build** one or two targets:

   ```sh
   cd "$SCRATCH/mcp-<topic>" && mkdir build && cd build
   ../configure --target-list=i386-softmmu,mips64el-softmmu
   nice make -j"$(getconf _NPROCESSORS_ONLN)"
   ```

   Python 3.12 or newer is needed. With `--without-default-features`,
   also give `--enable-hmp`.
5. **Test.** The fix goes straight to `master`, so test it well.
   - `meson test qtest-i386/mcp-test` must pass. Add a test for the
     fix when you can.
   - Try the fix on a real guest: a **copy** of a VM (`cp -c` on
     macOS, `cp --reflink` on Linux), started with the new binary.
     Use the new bridge too: `build/tools/lemu-mcp/lemu-mcp`.
   - Never touch a VM you did not start.
6. **Docs.** When a tool changes, change its QAPI doc comment and
   `MCP.md`. When a rule changes, change `mcp_instructions` in
   `monitor/mcp-common.c` and the list in `MCP.md` together. The rules
   must stay under 4096 bytes: Claude Code drops the rest, and the
   build fails. Put details in the tool descriptions.
7. **Commit.** `subsystem: lowercase summary`, such as
   `mcp: wait-screen ignores the blinking caret`, then a short body in
   plain English: what was wrong, what changed, how it was tested. No
   `Signed-off-by`. `Co-Authored-By` is fine. One fix per commit.
8. **Check before you push.** Only your commits, no `Signed-off-by`,
   no private files, nothing new in `contrib/`:

   ```sh
   git fetch origin
   git log --format='%h %s%n%b' origin/master..HEAD | grep -i signed-off-by
   git diff --stat origin/master...HEAD
   ```

9. **Push access: push to `master`.**

   ```sh
   git rebase origin/master      # only your own unpushed commits
   git push origin HEAD:master
   ```

   If the push is refused because `master` moved, fetch, rebase and
   push again. Never force-push.

   **No push access: open a pull request.**

   ```sh
   git push <your-fork> HEAD:refs/heads/mcp/<topic>
   gh pr create -R tenox7/lemu --base master --head <you>:mcp/<topic> \
     --title "<the commit summary>" --body "<what, why, how tested>"
   ```

   One fix per pull request. Keep it small. Never merge your own pull
   request: the owner does that.
10. **Go back** to the user's job. Remove the worktree.

## When there is no fix

Only when a fix needs facts nobody has (such as real hardware):

```sh
gh issue create -R tenox7/lemu --title "mcp: <short summary>" --body "<text>"
```

Put in:

- the tool and its arguments
- what happened, and what you expected
- why you could not fix it
- the machine and the guest system, such as `40p, AIX 4.3.3`
- the LEMU git id: `qemu-system-<arch> -version`
- the steps to see it again

## Keep private data out

Commits, pull requests and issues are public. Leave out user names, home
paths, host names, IP and MAC addresses, licence keys, passwords, and
screenshots that show private data. Never commit the private files in
`mcp/` (`GUIDE.md`, `EVIDENCE.md`) or files in `contrib/`.
