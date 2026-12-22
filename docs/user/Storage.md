# User Handbook - Data, savefiles and storage

## Cheats

Cheats can be placed in two ways:

**Method 1** (applies regardless of game build ID):
- Right-click the game and choose **Open Mod Data Location**.
- Create a file whose name starts with `cheat_` (for example `cheat_mycheat.txt`).
- Write the cheat into that text file.

This method does not filter by build ID, so cheats written for another version of the game will still be loaded.

**Method 2** (scoped to a specific build ID):
- Right-click the game and choose **Open Mod Data Location**.
- Create a subfolder for the cheat (for example `My cheat`), and inside it a `cheats` folder.
- Inside `cheats`, create `<build_id>.txt` using the first 16 hexadecimal characters of the game's `main` build ID (you can find it in the log on a `Querying NSO patch existence for build_id=..., name=main` line).
- Write the cheat into that text file.

Cheats can be enabled or disabled per game in **Properties → Add-Ons** (or **Configure Game → Add-Ons**). To remove a cheat, delete the file or folder.

## Savefiles

To import or back up a game's save data on desktop:

1. Start the game once so Lichii creates its save directory, then stop the game.
2. Right-click the game in the library and select **Open Save Data Location**.
3. Copy your save file(s) into that directory (some games use a single file, others use multiple files or subfolders).
4. Close the file manager and launch the game to verify the save loads.

## Maintaining a library

### ZFS

One way to keep a library of game archives compact on Linux/BSD is a ZFS dataset compressed with zstd:

```sh
sudo zfs create zroot/switch
sudo zfs set compression=zstd zroot/switch
```

Add the mounted dataset (e.g. `/zroot/switch`) as a game directory and ensure appropriate permissions (`chmod 755 /zroot/switch/*`).
