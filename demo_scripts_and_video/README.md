# Screencasts

| script | recording | demo | length |
|---|---|---|---|
| `screencast.sh` | [checkpt_demo_video.mov](checkpt_demo_video.mov) | every kind of checkpoint | about 5 min |
| `recovery.sh` | [recovery_demo_video.mov](recovery_demo_video.mov) | crash recovery: commit/crash, orphans, no early block reuse, superblock mirror, backup roots, crash at every write | about 5 min |

Both are recorded the same way (Option A or B below); replace the script name.

---

# Screencast: every kind of checkpoint

**Recording:** [checkpt_demo_video.mov](checkpt_demo_video.mov)

`screencast.sh` plays the whole demo by itself: it types each command
character by character into the real `btrfs-shell`, with a title card and
captions for each part. It takes about 5 minutes.

| part | shows |
|---|---|
| 1. Manual | `checkpoint`, reading old versions with `ckpt-cat` / `ckpt-ls`, `rollback-to` |
| 2. Auto | `auto 3` + `commit`: one checkpoint per commit, oldest removed after 3 |
| 3. Pre/post | `pre`, an "upgrade", `post` (prints what changed), `undo`, redo |
| 4. Rollback N | `rollback 6`, `rollback 7`, `rollback 3`, `rollback-drop 3` |
| 5. Crash | `commit`, changes, `crash`, restart: committed checkpoints come back |

## Option A: record it yourself (no installs)

1. `make`
2. Make the terminal large (font about 18 pt, ~140×40).
3. macOS: press **Cmd+Shift+5**, choose *Record Selected Portion* around the terminal, click *Record*.
4. Run `./screencast/screencast.sh` and keep your hands off the keyboard.
5. When the "Recap" card has been on screen a few seconds, stop the recording from the menu bar.

`SPEED=fast ./screencast/screencast.sh` does a quick rehearsal with no pauses.

## Option B: render the video automatically with VHS

```sh
brew install vhs
vhs screencast/checkpoints.tape     # writes screencast/checkpoints.mp4 and .gif
```
