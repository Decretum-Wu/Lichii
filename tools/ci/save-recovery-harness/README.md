# Capture the Windows save recovery dialogs

Use `capy/egla545-save-recovery-harness` only. Do not merge the harness.

1. On the branch with the recovery change, run `release-binaries` with `publish_release=false`.
2. In the harness branch's `target.json`, set `run_id` to that run, `artifact` to its
   `lichii-windows-x86_64-<full commit SHA>` artifact, and `mode` to `recovery`.
3. Push the target change. The **Save recovery screenshots** Actions run downloads the
   production binary onto a GitHub-hosted Windows runner and generates a new portable `user`
   directory next to it. In `recovery` mode, the fake saves go in `user/test-saves` and the
   fake profile stays in `user/nand`. Do not provide your own profile, keys, games, or saves.
4. Download `save-recovery-screenshots`. Check `01-recover-save-data.png`,
   `02-review-save-conflicts.png`, and the matching `before` and `after` manifests in
   `summary.json`, including the profile file's hash and modification time. The harness opens
   the merge preview without applying it.

The conflict is for title `01007EF00011E000`: the destination save is from April 6, 2026, and
the orphan's save is from November 23, 2026. Each side also has one title not found on the other.

For the old warning, set `mode` to `baseline`, `run_id` to `47700743353`, and `artifact` to
`lichii-windows-x86_64-122559c1ca5e0081e84780a0da1485ac0079189b`. This captures
`00-legacy-warning.png` without clicking OK.
