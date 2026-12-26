// Every mutation the UI can start (product spec §4.3, §4.4, §4.7–§4.12). Each action is a
// MutationSpec run on the engine's mutation (or network) queue through plain git (G2) and
// recorded in the undo journal. Outcomes come back as MutationFinishedEvents; per-request
// callbacks let the caller react (e.g. offer "Stash and switch").
#pragma once

#include <core/Engine.hpp>
#include <libgg/NativeRebase.hpp>
#include <libgg/Rewrite.hpp>

#include <functional>
#include <map>
#include <set>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ggui {

// A fully staged file to discard back to HEAD (index and working tree). `remove`: the path is new
// (added, copied, renamed-to, or HEAD is unborn), so it leaves the index and is deleted; `oldPath`
// (renames) is restored from HEAD.
struct StagedDiscard {
    std::string path;
    std::string oldPath;
    bool remove = false;
};

// One branch to delete: on the listed remotes and, when `local` is set, locally.
struct BranchDelete {
    std::string name;
    bool force;
    std::vector<std::string> remotes;
    bool local;
};

// A submodule row to discard: the submodule goes back to the commit that the superproject expects.
// `staged`: the gitlink change is staged (the index goes back to HEAD first); `kind` is the kind of
// the staged change. `clean`: untracked files inside the submodule are deleted too.
struct SubmoduleDiscard {
    std::string path;
    bool staged = false;
    core::ChangeKind kind = core::ChangeKind::Modified;
    bool clean = false;
};

class Session;

enum class PullMode { Config, Merge, Rebase, FastForwardOnly };
enum class CommitMode { Index, StageAllTracked, StageSelected };
enum class Side { Ours, Theirs };

// The messages git writes for a revert and for `cherry-pick -x` (§4.3):
//   Revert "<subject>"\n\nThis reverts commit <id>.
//   <message>\n\n(cherry picked from commit <id>)
// Neither ends with a newline. A message that already has that line does not get it twice.
std::string revertMessage(const std::string& message, const std::string& id);
// The message of a revert of part of a commit: the same, with "This reverts part of commit <id>:
// <what>." (<what> is the paths joined by ", " or "some lines of <path>").
std::string revertPartMessage(const std::string& message, const std::string& id, const std::string& what);
std::string cherryPickMessage(const std::string& message, const std::string& id);

// Called when a merge or `git commit` stopped with MERGE_HEAD set. True when no index entry is unmerged:
// then a hook refused the commit. It sets ctx.result (the merge message) and ctx.info (`output`) for
// Actions::onMergeStep. False: a conflict stop, nothing changes.
bool noteRefusedMergeCommit(core::MutationContext& ctx, const std::string& output);

class Actions {
public:
    using Callback = std::function<void(const core::MutationFinishedEvent&)>;

    explicit Actions(Session& session);

    void onFinished(const core::MutationFinishedEvent& event);
    // "" when free; otherwise the running mutation (conflicting actions are disabled).
    std::string busy() const;
    std::string busyTooltip() const;

    core::RequestId run(std::string label, std::function<void(core::MutationContext&)> fn, Callback done = {},
        bool network = false, bool journal = true, bool refreshAfter = true, bool createsCommits = false);

    // ---- files (§4.4) ---------------------------------------------------------------------
    void stage(const std::vector<std::string>& paths);
    void unstage(const std::vector<std::string>& paths);
    void discard(const std::vector<std::string>& tracked, const std::vector<std::string>& untracked,
        const std::vector<StagedDiscard>& staged = {}, const std::vector<SubmoduleDiscard>& submodules = {});
    void stageAll();
    void unstageAll();
    void stageModified();
    void intentToAdd(const std::vector<std::string>& paths);
    // Adds the pattern lines (see libgg/Ignore.hpp) to the .gitignore in the root of the working tree, or to
    // .git/info/exclude when `exclude` is set. Lines that the file has already are skipped. Undo does not
    // restore the file.
    void addIgnore(const std::vector<std::string>& lines, bool exclude);
    void markResolved(const std::vector<std::string>& paths);
    // First-class conflicts in working tree files: side `side` (0-based) for every region, or
    // only region `region` (0-based).
    void takeConflictSide(const std::vector<std::string>& paths, int side, int region = -1);
    // Stages 1–3 from the file's regions, then the configured merge tool. `pair` k (0-based)
    // resolves sides k and k+1 (with the base between them); for a two-sided conflict it must
    // be 0. On an N-sided conflict (N >= 3) success folds the pair into one term, leaving the
    // file a first-class conflict with one side fewer.
    void mergeToolFirstClass(const std::string& path, int pair = 0);
    void deleteFiles(const std::vector<std::string>& paths);
    // A patch (hunk/line staging, discard, Apply patch…).
    void applyPatch(const std::string& label, const std::string& patch, bool cached, bool reverse, Callback done = {});

    // ---- commits (§4.3) -------------------------------------------------------------------
    void commit(const std::string& message, bool noVerify, CommitMode mode, const std::vector<std::string>& selected,
        Callback done = {});
    // Commits only the unstaged and untracked changes; the staged ones stay staged.
    void commitWorktree(const std::string& message, Callback done = {});
    // Amends HEAD. Rewriting commits that are already on a remote asks first ("Rewrite published
    // history?"); `declined` runs when that is cancelled. `stage`: stages files first, in the same
    // operation; a failed amend puts the index back.
    using StageStep = std::function<void(core::MutationContext&)>;
    void amend(const std::string& message, bool noVerify, bool messageOnly, Callback done = {},
        std::function<void()> declined = {}, StageStep stage = {});
    // Amends HEAD with the staged changes; with nothing staged, with all modified files.
    // `untracked`: the untracked files too.
    void squashIntoHead(bool untracked);
    // Amends HEAD with the staged changes and the files that resolve its first-class conflicts.
    void amendResolution();
    // `branch`: advance that local branch (at the first parent) and switch to it.
    void newCommit(const std::vector<std::string>& parents, bool detach, const std::string& message = {},
        const std::string& branch = {});
    // `edit`: Edit commit (the target detached, with an edit session to return from).
    // A branch that another worktree has: a dialog asks to detach that worktree first. `detachOther` is the
    // path of that worktree after the user agrees: the mutation detaches it and then switches (all or nothing).
    // `fastForwardTo`: a remote-tracking branch; when `target` is strictly behind it, `target` moves to it
    // after the switch (no other case moves it).
    void checkout(const std::string& target, bool detach, bool stashFirst = false, bool edit = false,
        const std::string& detachOther = {}, const std::string& fastForwardTo = {});
    void editCommit(const core::Oid& id);

    // ---- branches, tags, remotes (§4.7) ---------------------------------------------------
    void createBranch(const std::string& name, const std::string& at, bool checkoutAfter);
    void renameBranch(const std::string& from, const std::string& to);
    void deleteBranch(const std::string& name, bool force, const std::vector<std::string>& remotes, bool local);
    // Deletes all the branches in one journaled operation. Undo restores all of them.
    void deleteBranches(std::vector<BranchDelete> items);
    void moveBranch(const std::string& name, const std::string& to);
    void moveTag(const std::string& name, const std::string& to); // local only; an annotated tag keeps its message
    // git reset --soft|--mixed|--hard <commit>: the current branch `branch` moves to `commit`. A hard reset
    // that would discard changes of tracked files, or an untracked file that `commit` also has, is refused
    // (Outcome::LocalChanges, which opens the "Discard changes" dialog) unless `confirmed`.
    enum class ResetMode { Soft, Mixed, Hard };
    void resetBranch(const std::string& branch, const core::Oid& commit, ResetMode mode, bool confirmed = false);
    void setUpstream(const std::string& branch, const std::string& upstream);
    void unsetUpstream(const std::string& branch);
    void fastForward(const std::string& branch);
    void createTag(const std::string& name, const std::string& at, const std::string& message);
    // Deletes the local tags with one `git update-ref --stdin` call.
    void deleteTags(std::vector<std::string> names);
    void pushTag(const std::string& remote, const std::string& tag);
    // Deletes the tags on one remote with one `git push --delete` call.
    void deleteRemoteTags(const std::string& remote, std::vector<std::string> tags);
    void addRemote(const std::string& name, const std::string& url);
    void removeRemote(const std::string& name);
    void setRemoteUrl(const std::string& name, const std::string& url);
    void setPruneOnFetch(const std::string& name, bool prune);

    // ---- worktrees (§4.7; ActionsWorktrees.cpp) -------------------------------------------
    // Add, remove, lock and unlock are journaled with the worktree they changed, so Undo does
    // the opposite (only from the worktree whose window ran them). Prune and repair are
    // journaled without anything Undo could restore.
    struct AddWorktree {
        enum class Mode { NewBranch, ExistingBranch, Detached };
        std::string path;        // absolute
        Mode mode = Mode::NewBranch;
        std::string branch;      // the new or existing branch
        std::string start;       // new branch: its start point; detached: the commit ("" = HEAD)
        bool force = false;      // --force
        bool checkout = true;    // false: --no-checkout
        bool lock = false;       // --lock [--reason]
        std::string reason;
    };
    void addWorktree(AddWorktree request, Callback done = {});
    // `git worktree remove`; a locked worktree is unlocked first (and locked again when that
    // fails). Changes in it are refused (Outcome::LocalChanges, which offers to delete them) unless
    // `force`.
    void removeWorktree(const std::string& path, bool force);
    void lockWorktree(const std::string& path, const std::string& reason);
    void unlockWorktree(const std::string& path);
    // `git worktree prune --dry-run --verbose` (not journaled): `done` gets git's lines in `result`.
    void previewPruneWorktrees(Callback done);
    void pruneWorktrees();
    void repairWorktree(const std::string& path);
    // A new ggui process on `path` (GG_GGUI names the program, else this ggui), detached.
    void openInNewWindow(const std::string& path);

    // ---- history editing (§4.3; in-memory rewrites) --------------------------------------
    // Builds the plan on the worker from the repository as it is then.
    using PlanBuilder = std::function<gg::rewrite::Plan(git_repository* repo)>;
    // Computes the rewrite in memory; asks for pre-flight decisions (non-text conflicts) and
    // confirmation (published commits, branches checked out elsewhere); then applies it as one
    // operation. Newly conflicted commits are reported in a notification. With `autostash`
    // local changes are stashed before applying and popped after, in the same operation.
    void rewrite(const std::string& label, PlanBuilder build, Callback done = {}, bool autostash = false);
    // Like rewrite(), but first asks whether to rewrite the other branches that descend from the
    // changed commits too, or only the history of HEAD.
    // `follow`: a commit id. When set, the finished event's `result` is its new id (a dropped commit: the id it went onto).
    void rewriteOlder(const std::string& label, PlanBuilder build, Callback done = {}, bool autostash = false, std::string follow = {});
    // `saved` runs when the new message is in the repository (also for rewordHead and stashReword).
    void reword(const core::Oid& commit, const std::string& message, std::function<void()> saved = {});
    // The same for HEAD, by git (an amend): it runs the commit hooks.
    void rewordHead(const std::string& message, std::function<void()> saved);
    void editAuthor(const core::Oid& commit, const std::string& name, const std::string& email);
    // A detached copy of the commit (or of it and its descendants) on its parent.
    void duplicate(const core::Oid& commit, bool withDescendants);
    // Folds `commit` into `target` (its parent by default); combine or keep the target's message.
    void squash(const core::Oid& commit, const std::string& target, bool combineMessages); // target "" = parent
    // Folds the commit's descendants (a linear chain) into it.
    // One commit from `commits` (newest first, each the parent of the one before; none a merge): the
    // oldest with the rest folded into it, carrying `message`.
    void squashRange(const std::vector<core::Oid>& commits, const std::string& message);
    void squashDescendants(const core::Oid& commit);
    void split(const core::Oid& commit, const std::vector<std::string>& paths, const std::string& firstMessage);
    // With descendants, `then` gets the names of the local branches that the drop removes (read from git).
    void abandon(const core::Oid& commit, bool withDescendants, std::function<void(const std::vector<std::string>&)> then = {});
    void restorePaths(const core::Oid& commit, const std::string& from, const std::vector<std::string>& paths);
    // `git restore --source=<from> --staged --worktree -- paths` (plain git).
    void restoreWorktree(const std::string& from, const std::vector<std::string>& paths);
    void mergeNative(const std::string& branch, const std::string& message = {});
    // HEAD's own commits (not on `branch`) replayed onto it.
    void rebaseHeadOnto(const std::string& branch);
    // `tipRev` (a branch, "HEAD" or a commit id) and its commits not on `destination` replayed onto it;
    // the other branches on the moved commits follow.
    void rebaseTipOnto(const std::string& tipRev, const std::string& destination);
    // Plain git rebase --onto: stops at conflicts (used when gg.firstClassConflicts is off).
    void rebaseTipOntoNative(const std::string& tipRev, const std::string& destination);
    void simplifyParents(const core::Oid& commit);
    void mergeIntoHead(const std::string& branch, const std::string& message);
    // Revert (`revert`) or cherry-pick the commits (History order, newest first) onto HEAD (a merge
    // against its first parent, `-m 1`). A revert takes the newest commit first, a cherry-pick the
    // oldest. With `andCommit`: a new commit on HEAD for each, built in memory (text conflicts
    // first-class, one ref update and one Undo, the branch or detached HEAD advances; a pick keeps
    // the author). Without: `git revert/cherry-pick --no-commit` into the index and working tree
    // (native conflicts stop at that commit and leave the Reverting/CherryPicking state), with the
    // messages waiting in MERGE_MSG. One commit that cannot be taken refuses all.
    void revertOrPick(const std::vector<core::Oid>& commits, bool revert, bool andCommit);
    // The inverse of the commit's change to `paths` or to the selected lines (`patch`, old -> new
    // as the commit's diff has them) onto HEAD (against the commit's first parent). With
    // `andCommit`: a new commit built in memory (text conflicts first-class, one Undo). Without:
    // not available yet.
    void revertChanges(const core::Oid& commit, const std::vector<std::string>& paths, const std::string& patch, bool andCommit);
    enum class MoveTo { Parent, Child, Active, WorkingTree, Discard };
    // Moves the commit's changes to selected files (`paths`) or selected lines (`patch`, old →
    // new as the commit's diff has them) to its parent, its child, the checked-out commit or
    // the working tree ("uncommit"); Discard rewrites the commit so it no longer
    // makes them (its descendants are rebased; published commits ask first).
    void moveChanges(const core::Oid& commit, MoveTo to, const std::vector<std::string>& paths, const std::string& patch);
    // Working tree files folded into `commit` (its descendants rebased; the files stay as they
    // are on disk).
    void absorb(const core::Oid& commit, const std::vector<std::string>& paths, Callback done = {});
    // Moves (or copies) `commit` right after `anchor` (or before it) in a linear chain.
    void reorder(const core::Oid& commit, const core::Oid& anchor, bool after, bool copy);

    // ---- network (§4.8) -------------------------------------------------------------------
    // Fetch updates only the remote-tracking branches that exist here (remote "" = all remotes). It
    // creates none: a remote with none gets a warning. Prune deletes those gone from the remote.
    // Tags fetches all tags. The git config stays unchanged.
    void fetch(const std::string& remote, bool prune, bool tags);
    // Fetches the named branches (into refs/remotes/<remote>/) and tags of one remote, and nothing else.
    // It prunes nothing. It does nothing when both lists are empty.
    void fetchRefs(const std::string& remote, std::vector<std::string> branches, std::vector<std::string> tags);
    // Deletes the named remote-tracking branches of one remote and the named local tags.
    // It does nothing when both lists are empty. Undo restores the refs.
    void forgetRefs(const std::string& remote, std::vector<std::string> branches, std::vector<std::string> tags);
    // Deletes the named full refs (for example refs/remotes/origin/x or refs/tags/t) with update-ref -d.
    // It does nothing when the list is empty. Undo restores the refs.
    void forgetRefs(std::vector<std::string> fullRefs);
    // <remote>/HEAD, the remote's default branch: re-read from the remote (remove = false) or deleted.
    void pull(PullMode mode, bool autostash = false);
    // Submodule commands for the submodule at `path`, relative to the working directory (GG-60). They
    // keep the commit of the superproject, except updateRemote: that one moves to the remote branch.
    void submoduleInit(const std::string& path);
    void submoduleUpdate(const std::string& path);
    void submoduleUpdateRemote(const std::string& path);
    void submoduleSyncUrl(const std::string& path); // copies the URL of .gitmodules, then updates
    // Removes the submodule: the working tree, the gitlink and the .gitmodules entry (staged). With `deleteData`
    // it also deletes the repository data in .git/modules, but only when no commit exists that is not on a remote.
    void submoduleRemove(const std::string& path, bool deleteData);
    // Adds a submodule (network). `path` is relative to the working directory. `branch` may be empty.
    void submoduleAdd(const std::string& url, const std::string& path, const std::string& branch);
    // "" when `path` can be the path of a new submodule; else the reason it cannot (empty, absolute or with "..").
    static std::string submodulePathProblem(const std::string& path);
    // "" when `url` holds no password; else the reason (scheme://user:password@host). GG-103: .gitmodules is committed.
    static std::string submoduleUrlProblem(const std::string& url);
    void push(const std::string& remote, const std::string& localBranch, const std::string& remoteBranch,
        bool setUpstream, bool forceWithLease, bool tags = false, std::string checkedOid = {}, std::optional<std::string> leaseOid = std::nullopt);
    // The oid of refs/remotes/<remote>/<branch> in the snapshot ("" = none). A force push dialog captures it when it opens.
    std::string trackingOid(const std::string& remote, const std::string& branch) const;
    // GG-22: a push with a .gitmodules file uses --recurse-submodules=on-demand: git pushes the submodules first.

    // ---- stash (§4.9) ---------------------------------------------------------------------
    void stashPush(const std::string& message, bool keepIndex, bool untracked, bool stagedOnly,
        const std::vector<std::string>& paths, Callback done = {});
    void stashApply(int index, const core::Oid& commit, bool pop, bool restoreIndex);
    void stashDrop(int index, const core::Oid& commit);
    // Rewrites the message of stash@{index} (a new stash commit, same content and position).
    void stashReword(int index, const core::Oid& commit, const std::string& message, std::function<void()> saved = {});
    // Renames stash@{index}: the same commit is stored again with `subject` as the stash list message.
    void stashRename(int index, const core::Oid& commit, const std::string& subject);
    void stashClear();
    void stashBranch(int index, const core::Oid& commit, const std::string& branch);
    void stashApplyFile(int index, const core::Oid& commit, const std::string& path);

    // ---- native in-progress operations and conflicts (§4.10) --------------------------------
    void continueOperation();
    void skipOperation();
    void abortOperation();
    void takeSide(const std::vector<std::string>& paths, Side side);
    void commitWithConflicts();
    void saveMergeMessage(const std::string& message);

    // ---- native interactive rebase (§4.13 execution 2) ------------------------------------------
    struct NativeRebase {
        std::vector<std::string> args;   // after `git rebase -i --empty=<empty>`: options, upstream, branch
        std::string empty = "stop";      // --empty: keep, drop or stop (Ask)
        gg::native::Prepared prepared;   // the todo and typed messages for `git gg sequence-editor`
        bool updateRefs = false;         // the todo has update-ref rows (git >= 2.38)
        std::string tipRef;              // the branch (or HEAD) must still be at `tip`
        std::string tip;
        bool checkTip = false;
    };
    // `git rebase -i` with GIT_SEQUENCE_EDITOR / GIT_EDITOR = `git gg sequence-editor`. A stop
    // (edit, break, failing exec, conflicts, a commit that became empty) is not an error: the
    // result is "stopped" and the message says why.
    void nativeRebase(NativeRebase request, Callback done = {});
    // Stopped interactive rebase: `git commit --amend --no-edit` when something is staged, then
    // `git rebase --continue`.
    void amendAndContinue();
    // "Edit remaining todo": `git rebase --edit-todo` with the sequence editor writing `todo`, so
    // git-rebase-todo is written exactly as --edit-todo writes it. Refused when git's list is no
    // longer `expected` (the rebase moved on meanwhile). The typed messages are kept for later
    // Continue steps.
    void editRemainingTodo(std::string expected, std::string todo, std::map<std::string, std::string> messages,
        Callback done = {});

    // ---- undo (§5 U1) ---------------------------------------------------------------------
    void undo(bool redo);
    void restore(const std::string& operationId);
    // Plans the restore of one operation and does not run it, then opens a dialog that lists each
    // ref that moves (or the reason the plan fails). The plan first runs the reconcile pass, which
    // can append journal records for plain git commands, like a refresh. Its Restore button calls restore().
    void confirmRestore(const std::string& operationId);

    // External tools (not journaled).
    void openInEditor(const std::string& path);
    void externalDiff(const std::string& path, const std::vector<std::string>& revs);
    void mergeTool(const std::string& path);

private:
    // Runs update-ref -d for each full ref as one operation with the given journal label.
    void forgetRefsAs(const std::string& label, std::vector<std::string> fullRefs);
    void handleDefault(const core::MutationFinishedEvent& event);
    // A step of a stopped rebase finished: stopping again shows git's message, errors a popup.
    void onRebaseStep(const core::MutationFinishedEvent& event);
    // Commits the merge in progress. `write`: MERGE_MSG gets `message` first.
    void commitMerge(bool write, const std::string& message);
    // A merge step finished: a commit that a hook refused opens the message dialog.
    void onMergeStep(const core::MutationFinishedEvent& event);

    struct RewriteState;
    // The core of rewrite() and rewriteOlder(): they differ only in `offerScope`.
    void rewriteStart(const std::string& label, PlanBuilder build, Callback done, bool autostash, bool offerScope,
        std::string follow = {});
    void rewritePrepare(const std::shared_ptr<RewriteState>& state);
    void amendNow(const std::string& message, bool noVerify, bool messageOnly, Callback done, StageStep stage);
    void rewriteDecide(const std::shared_ptr<RewriteState>& state);
    void rewriteApply(const std::shared_ptr<RewriteState>& state);

    Session& m_session;
    std::map<core::RequestId, Callback> m_callbacks;
    std::set<core::RequestId> m_networkRuns; // fetch, pull, push...: the remotes' tags may have changed
};

// `git rebase <args>` moving a stopped rebase on (ActionsRebase.cpp): git's editor gets the
// messages typed for this rebase; stopping again further on is not an error (ctx.info says why).
void rebaseStep(core::MutationContext& ctx, std::vector<std::string> args);

// An amend replaced `before` with HEAD's commit: deletes the keep ref of `before` in the same
// operation (Actions.cpp), so that Undo brings it back. Nothing to do without that ref or when the
// amend made no new commit. The rule applies only when no native rebase is in progress: the finish
// of the rebase owns that case. The new commit gets its keep ref from the operation's maintenance.
void dropAmendedKeep(core::MutationContext& ctx, const std::string& before);

// Runs `git <args>` on exactly these paths (no patterns). The paths go through stdin: a command line with
// many paths is too long for Windows. An empty list does nothing.
void gitWithPaths(core::MutationContext& ctx, std::vector<std::string> args, const std::vector<std::string>& paths);
// `git clean -f` on exactly these paths, in batches (clean reads no paths from stdin).
void cleanPaths(core::MutationContext& ctx, const std::vector<std::string>& paths);

} // namespace ggui
