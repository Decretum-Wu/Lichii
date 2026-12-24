# Saves that aren't linked to a user

At start, Lichii can say that some saves aren't linked to a user. It found save folders that belong to none of the users in your profile settings.

**Don't delete these folders. They may hold your game progress.** The saves in them are still on disk, but games can't find them. It's safe to leave the folders where they are.

This can happen when the list of users was lost or replaced, or when your NAND folder comes from another install. Earlier versions of Eden and yuzu could also read the users from the wrong place if the NAND folder wasn't the default one.

## Which folder is which?

Every user has a folder with a 32-character name in `nand/user/save/0000000000000000`. The message shows the names of the folders without a user, and those of your users. Inside each folder, every game has its own folder, named after its title ID.

The dates of the files show which save is the most recent one.

## Getting a save back

1. Close Lichii and any other emulator that uses the same folder.
2. Copy the whole `nand/user/save` folder to a safe place outside the Lichii folder. Keep this copy until your games load the right saves.
3. Open the folder without a user, and copy the folder of the game you want back.
4. Paste it into your user's folder, but only if that folder has no folder for the game yet.
5. Start Lichii and check the save in the game.

If your user already has a folder for that game, it holds a different save. Don't merge the two folders or replace files. To use the older save, first move your user's folder for that game to a safe place, then paste the other one. You can swap them back later.

To keep both sets of saves, create a new user in the profile settings and start a game with it once. Lichii then makes a folder for that user, and you can copy the saves into it.

The message stays until no folder without a user is left. Once your games load the right saves, move the old folder out of `nand/user/save/0000000000000000` to a safe place.
