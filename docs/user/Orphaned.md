# Recover save data

Lichii shows **Recover save data** when it finds saves that aren't linked to a user. The saves are
still on disk, but games won't find them under your current profile.

Select a folder to see the games it holds and when the saves last changed. Games without available
name information are shown by title ID. Before trying recovery, close any other emulator using
the same user folder.

- **Restore as a user** registers a new user for the folder and leaves the save files where they are.
  Select the new user in your profile settings before starting a game.
- **Merge into a profile** moves saves for games the destination profile doesn't already have.
  If both folders have a save for the same game, the destination's save stays as it is. The
  unlinked copy is in the backup. Lichii recommends a destination when exactly one profile has
  no overlapping saves.
- **Back up and hide** moves the entire folder out of the active saves without linking it to a user.
- **Not now** leaves the folders where they are. Lichii can ask again on its next launch.

Both merge and backup keep a verified copy of the entire original folder under `save-recovery`
in Lichii's user directory. They move the original folder aside without discarding it, in case
another program writes to it during recovery. The dialog shows both locations. If an operation
fails, the original save folder stays in place. On platforms that can't move save folders without
risking replacement, Lichii offers only **Restore as a user** and **Not now**.
