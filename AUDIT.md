# GoodGit audit (2026-12-26)

**What this repo does:** GoodGit is a desktop program for Git on Linux and Windows (`ggui`), with a small command line tool (`git gg`).
It shows history, stages changes, rewrites commits and can undo most actions.
It keeps a list of all actions in a file (the "journal") and can download its own updates.

**Assumed load:** one person, a few windows open on the same repository, and up to about 100,000 commits.

Each finding shows how we know it:

- **[reproduced]**: we ran the case in a scratch repository, with the existing `git-gg` program or with plain Git.
- **[read]**: we only read the code.

Paths without a folder are in the folder of the first path of the same finding.

## State of the findings (2026-12-26)

- All 20 findings and the five smaller findings are fixed in the working tree. The text below describes the code before the fixes.
- Finding 20: the owner decided to delete `libgg/HooksLegacy.*` and `libgg/Legacy.*`. The command `git gg hooks` is deleted with them.
- Finding 19e: `wget` cannot limit the scheme of a redirect. The specification now says this. The SHA-256 test stays.

## Must fix

1. **One commit message that is not UTF-8 stops Undo and all recorded actions** (`Source/libgg/Reconcile.cpp:L201-215`, `L115`) [reproduced]
   - **What this is:** UTF-8 is the usual way to store text. This code copies commit messages from Git's own log (the "reflog") into the journal.
   - **Problem:** Commit with a Latin-1 message such as `caf\xe9`. The journal writer refuses the bytes, so `git gg undo`, `new` and `op log` all fail. They still fail after the next normal commit. In `ggui`, each recorded action takes the same path (`Source/core/Engine.cpp:L655-668`) [read].
   - **Fix:** In `HeadLog::at`, replace invalid bytes one time, when the message is read. Add one test with a Latin-1 message.
   - **If we skip it:** One old script or one imported commit makes the program unusable in that repository.

2. **Discard of one file also discards other files** (`Source/app/shell/Actions.cpp:L40-46`) [reproduced]
   - **What this is:** `withPaths` gives file names to Git for stage, discard, delete and stash.
   - **Problem:** Git reads these names as patterns. In a pattern, `[1]` means "the character 1". A discard of `a[1].txt` also reverts `a1.txt`. A delete of the new file `n[1]` also deletes `n1`. Web projects often have names such as `app/[id]/page.tsx`.
   - **Fix:** Put `:(literal)` before each path in `withPaths`. Do the same for the direct calls at `L683`, `L699`, `L723`, `L801` and `L1825`. We tested this prefix with `restore`, `checkout`, `add`, `rm`, `stash push` and `clean`. Add one test.
   - **If we skip it:** The user loses work in a file that they did not select. Undo does not bring back changes that were never staged.

3. **Stage or discard of one line can damage the line before it** (`Source/app/util/PatchBuilder.cpp:L54-66`) [reproduced]
   - **What this is:** This code builds a small patch from the lines that the user selects.
   - **Problem:** The old file is `a`, `b` with no newline at the end. The new file is `a`, `b`, `c`. Stage only `c`, and the staged file becomes `a`, `c`: line `b` is gone. Discard only `c`, and the file becomes `a`, `bb`.
   - **Fix:** When the old last line has no newline, also select its `-` line and all `+` lines of that block up to the last selected one. Extend the random test, which now always uses a final newline.
   - **If we skip it:** The user commits a file with a missing line and gets no warning.

4. **Rewritten commits can get the wrong name and email** (`Source/libgg/Rewrite.cpp:L547-560`, `NewCommit.cpp:L64`) [reproduced]
   - **What this is:** The program asks libgit2 (a Git library) for the user's name and email.
   - **Problem:** libgit2 does not know the Git setting `includeIf "hasconfig:remote.*.url:..."`. People use it to have a work identity and a private identity. In our test, `git gg new` made commits as "Private" and Git itself used "Work".
   - **Fix:** Ask Git one time with `git var GIT_AUTHOR_IDENT` and `git var GIT_COMMITTER_IDENT`. Use the result here and in `Source/app/shell/Rewrites.cpp:L101`.
   - **If we skip it:** A private email address can go into a company repository, or the reverse.

5. **Rewrites remove commit signatures without a warning** (`Source/libgg/Rewrite.cpp:L570`, `NewCommit.cpp:L78`) [reproduced]
   - **What this is:** A signature proves who made a commit. Some teams accept only signed commits.
   - **Problem:** With `commit.gpgsign=true` and three signed commits, `git gg new --before HEAD~1` made new commits with no signature. `git rebase` signs them again.
   - **Fix:** Smallest: show a warning before a rewrite when a commit is signed or `commit.gpgsign` is on. Complete: sign with the user's configured program.
   - **If we skip it:** The server refuses the push, or unsigned commits go into a repository that must have signatures.

6. **Rewrites break commit messages in old text encodings** (`Source/libgg/Rewrite.cpp:L570-571`) [reproduced]
   - **What this is:** A commit can say that its message uses an encoding other than UTF-8.
   - **Problem:** The rewrite keeps the bytes but drops the note about the encoding. A commit marked `ISO-8859-1` then shows broken letters in `git log`.
   - **Fix:** Give the encoding of the source commit to `git_commit_create`. When the user types a new message, use UTF-8.
   - **If we skip it:** A rewrite of old history damages names and messages permanently.

7. **A wrong path in "Use a file from disk" commits an empty file** (`Source/libgg/Rewrite.cpp:L425`) [read]
   - **What this is:** When a rewrite has a conflict, the user can type the path of a file to use as the result.
   - **Problem:** When the file cannot be read, the code uses empty text: `readFile(r.file).value_or("")`. One typing error puts an empty file into the commit.
   - **Fix:** Throw an error, "cannot read <file>", when the read fails.
   - **If we skip it:** File content disappears from history and the program reports success.

8. **The rebase editor can use a row that no longer exists** (`Source/app/panels/RebasePanel.cpp:L1471-1476`, `L545-556`) [read]
   - **What this is:** Shift+click selects all rows between the last clicked row (the "anchor") and the new one.
   - **Problem:** Click the last row, turn off "Update refs" so that the list becomes shorter, then Shift+click the first row. The selection now has rows past the end. The key `p` then changes memory outside the list.
   - **Fix:** Call `m_anchor.reset()` in `undo`, `setUpdateRefs` and `setAutosquash`. In `clickRow`, ignore rows past the end.
   - **If we skip it:** `ggui` can crash, and the user loses the rebase plan.

9. **A second window can delete an update that is ready to install** (`Source/app/platform/SelfUpdater.cpp:L290-309`, `SelfUpdate.cpp:L541-575`, `L967`) [read]
   - **What this is:** Each `ggui` process downloads updates into the same folder and removes old files there.
   - **Problem:** Window A says "Restart now". Window B starts and cleans the folder. The user clicks the button in A, and `ggui` closes with no update and no restart (`Source/app/main.cpp:L296-316`).
   - **Fix:** Before the program closes, check that the install script exists. Hold one lock file during the download and until the restart. Add a test with two updaters.
   - **If we skip it:** The program disappears when the user clicks "Restart now".

10. **An action on one line also undoes a rename or a file mode** (`Source/app/util/PatchBuilder.cpp:L29-32`, `L125`) [reproduced]
    - **What this is:** The small patch from finding 3 starts with lines about the whole file, such as "rename from" and "old mode".
    - **Problem:** Unstage one line of a renamed file, and the staged rename is also undone. Discard one line of a script, and the script can lose its "executable" mark.
    - **Fix:** Omit the rename and mode lines when only a part of the file is selected. For a rename, use the new name on both sides.
    - **If we skip it:** The user commits a wrong rename or a script that does not start.

## Should fix

11. **Actions on many files fail on Windows** (`Source/app/shell/Actions.cpp:L40-46`) [read]
    - **What this is:** All selected paths go on one command line. Windows permits about 32,000 characters there.
    - **Problem:** About 700 paths of normal length are too many. "Discard all" (`SessionDialogs.cpp:L626-631`) first resets the files, then the delete of new files fails, so the work is half done.
    - **Fix:** Send the paths through standard input with `--pathspec-from-file=- --pathspec-file-nul`. `git clean` does not have this option, so call it in batches. Do this together with finding 2.
    - **If we skip it:** Large changes, for example after a code formatter, cannot be staged or discarded by selection.

12. **A second process erases repositories and aliases from the settings** (`Source/app/shell/Settings.cpp:L570-637`) [read]
    - **What this is:** Each `ggui` process writes the full settings file.
    - **Problem:** Processes A and B are open. The user adds a repository in A. Then B saves its settings, and the new repository is gone. Only `repoState` is merged with the file on disk.
    - **Fix:** Merge `recent` and `repositories` in the same way as `repoState`. Add one test with two settings objects.
    - **If we skip it:** The repository list loses entries at random.

13. **"Push tag" and "Pull then push" do not check for conflicted commits** (`Source/app/shell/Actions.cpp:L1356-1370`, `L2058-2073`) [read]
    - **What this is:** An experimental option lets a commit contain an unsolved conflict. Normal push refuses such commits (`L1969-1992`).
    - **Problem:** These two actions do not call that check. With `gg.firstClassConflicts` on, they can send an unsolved conflict to the server.
    - **Fix:** Call `refuseConflicted` in both actions.
    - **If we skip it:** Other people get files with conflict markers. The option is off by default, so few users see this now.

14. **Unstage fails in a new repository** (`Source/app/shell/Actions.cpp:L181`, `L253`) [reproduced]
    - **What this is:** Before the first commit, unstage uses `git rm --cached`.
    - **Problem:** Stage a new file, edit it again, then unstage it. Git refuses and exits with an error.
    - **Fix:** Add `-f` to both calls. With `--cached`, Git does not touch the file on disk.
    - **If we skip it:** A user in a new project cannot unstage a file from the program.

15. **"Load more" disappears after a jump to an old commit** (`Source/core/History.cpp:L140`) [read]
    - **What this is:** The history list loads in parts. A jump to a commit ("reveal") loads until that commit is found.
    - **Problem:** The jump uses no size limit, so the code decides that the list is complete. The button goes away and older commits cannot be seen. A jump to a commit that no branch holds also reads the full history (`L451-475`).
    - **Fix:** Set `truncated` when the walk stops before its end, also for a jump. "Load more" must then add to the number of rows already shown (`Engine.cpp:L410`).
    - **If we skip it:** The history looks shorter than it is.

16. **A typed commit message is lost when the save fails** (`Source/app/panels/InfoPanel.cpp:L317-318`) [read]
    - **What this is:** The user can edit an old commit message and click "Save message".
    - **Problem:** The code deletes the draft before the save succeeds. When the user cancels the "Rewrite published history?" question and selects a different commit, the text is gone.
    - **Fix:** Delete the draft only when the action succeeds. Then remove the `m_saved` flag.
    - **If we skip it:** The user types long messages again.

17. **Some lists do the same work again in every frame** (`Source/app/panels/SidePanels.cpp:L1029-1034`, `L1411-1413`, `L516`; `ChangesPanel.cpp:L582-608`, `L653-680`) [read, not measured]
    - **What this is:** The window is drawn many times each second. Work in the draw code repeats each time.
    - **Problem:** The branch and tag lists build a text for every branch and tag in each frame, and they also draw rows that are not visible. An open file menu checks each selected file on disk in each frame and compares all staged files with all unstaged files.
    - **Fix:** Build these lists in the click handler or when the data changes. Use a set for the compare. Use `ImGuiListClipper` for the long trees. Drag of a commit also walks history per branch on the drawing thread (`HistoryPanel.cpp:L545-609`); measure that before you change it.
    - **If we skip it:** The program becomes slow in repositories with thousands of tags or changed files.

18. **The README promises a feature that is off** (`README.md`, "Why ggui") [read]
    - **What this is:** The README says "A rebase or merge never stops halfway".
    - **Problem:** This is true only with `gg.firstClassConflicts`, which is experimental and off by default (`docs/spec/product.md:L607`, `L915`).
    - **Fix:** Add "experimental, off by default" and the name of the setting.
    - **If we skip it:** A new user meets a stopped rebase and thinks that the program is broken.

19. **Five small errors with paths and options** (locations below) [a, b reproduced with plain Git; e from the wget manual; c, d read]
    - **What this is:** Small places where a special name or option goes to another program incorrectly.
    - **Problem:**
      - a. Line staging stays available while the view hides white space changes (`Source/app/panels/DiffPanel.cpp:L200-214`). Git then refuses the patch.
      - b. The search for files in conflict reads names without `-z` (`Source/app/shell/Actions.cpp:L794`). Git puts quotes around a name such as `ä.txt`, so the file is not found.
      - c. An apostrophe in the install path breaks the interactive rebase (`ActionsRebase.cpp:L29-36`).
      - d. The editor gets the plain file name (`Actions.cpp:L2674`). An editor can read a name such as `-x` or `+!cmd` as an option. With nvim and no terminal, the command did not run in our test.
      - e. `wget --https-only` works only in recursive mode (`Source/app/platform/Fetch.cpp:L608`), so a redirect to HTTP is possible. The later checksum test limits the risk.
    - **Fix:** a: turn off line actions in that view. b: add `-z`. c: escape the apostrophe. d: put `./` before the name. e: set `--max-redirect=0` and follow only HTTPS addresses, or correct the spec.
    - **If we skip it:** Each case is rare, but the error text does not help the user.

## Nice to have

20. **Delete dead code and merge copies** (many files, see the list) [checked with a search of the full tree]
    - **What this is:** Code that nothing calls, and code that exists two or three times.
    - **Problem:** Each reader must read it and each change must keep it correct. For example, `modeText` exists three times.
    - **Fix:**
      - Delete (about 75 lines): `Actions::deleteTag`, `Actions::deleteRemoteTag`, `Session::showBranchFromCommitDialog`, `menuItemDimPrefix`, `selectableDimPrefix`, `App::gitCheck()`, `Session::operationsPanel()`, the setting `expandStagesOnCheckout`, and the unused list `tracked` in `showDiscardAllDialog`.
      - Merge (about 70 lines): `readRemoteTags` with `readRemoteBranches` (`Source/core/Engine.cpp:L855-905`), `replayWithout` with `appendOthers` (`Source/app/shell/Rewrites.cpp:L578-643`), the three `modeText`, and the two `pathUtf8`.
      - Owner decision (263 lines): `libgg/HooksLegacy.*` and `libgg/Legacy.*` clean up data from 2026-09-27 to 2026-09-30. Delete them when nobody has such a repository.
    - **If we skip it:** Nothing breaks. The code stays larger than necessary.

Five smaller findings are not in the list:

- A cancelled summary job shows a partial list (`Source/core/Engine.cpp:L962-990`).
- `git gg ui` hides the error output of `ggui`.
- The font checksum is not tested when the file already exists (`cmake/Dependencies.cmake:L161-173`).
- Each `.deb` package has the version 0.1.0 (`cmake/Packaging.cmake:L67`).
- `.test-results/` is not in `.gitignore`.

---

**Verdict:** Not healthy yet. Fix 1, 2 and 3 first (Undo stops, and user work can be lost), then 4 to 6 (rewritten commits are not correct).

**Lean:** -145 lines, -0 dependencies possible. With the owner decision in finding 20: about -408 lines.

**Not checked:**

- We did not build the program and did not run the test suite.
- We did not run anything on Windows, and we did not operate the `ggui` window. The Windows code was only read.
- Not read: `Theme.cpp`, `Dialogs.cpp`, `AppWelcome.cpp`, `RepoTree.cpp`, `core/Types.cpp`, `ContextMenu.cpp`, `Process.cpp`, `FilterExpr.cpp`, `CPM.cmake`, most headers and most test files.
- Read only in part: `DiffPanel`, `Readers`, `Engine`, `App`, `AppChrome`, `Widgets`, `CommitMenu`, `BlamePanel`, `InfoPanel`, `Platform`, `PathSetup`, `Markers`, `gitgg/main.cpp`.
