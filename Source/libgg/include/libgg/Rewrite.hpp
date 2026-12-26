// In-memory history rewrites (product spec §3, §4.3, §4.10, §5 R1/R2).
//
// A rewrite is a list of steps (pick a commit onto new parents, squash one into the previous
// step, create an empty commit, …) computed entirely in memory: every object goes to an
// in-memory object store, so a rewrite that is cancelled (or needs pre-flight decisions)
// leaves the repository byte-identical. Text conflicts become first-class conflicts in the
// file content (marker algebra, docs/spec/conflict-markers.md §7) and never stop the rewrite;
// non-text conflicts are collected for the pre-flight dialog and need a Resolution.
//
// Applying writes the objects as one pack, moves every ref in one `git update-ref --stdin`
// (reference-transaction hooks fire natively), updates the working tree with
// `git read-tree -m -u`, runs post-rewrite / post-checkout through `git hook run` and adds the
// old→new mapping to the current journal operation.
#pragma once

#include "libgg/Cancel.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

struct git_repository;

namespace gg::rewrite {

struct Person {
    std::string name;
    std::string email;
    std::int64_t time = 0;   // seconds since the epoch
    int offset = 0;          // minutes east of UTC
    bool operator==(const Person&) const = default;
};

struct Step {
    enum class Kind {
        Pick,    // the source commit's change (against its first parent) on new parents
        Squash,  // the source commit's change folded into the previous step's commit
        Empty,   // a new empty commit (tree of its first parent, or `tree`)
        Merge,   // a new merge commit of its parents (tree merged in memory, conflicts first-class)
    };
    Kind kind = Kind::Pick;
    // Original commit id (Pick, Squash; Merge: the merge it recreates, whose message and author it
    // keeps and which it replaces, as `git rebase -i --rebase-merges`' `merge -C`).
    std::string source;
    std::string key;         // how later steps refer to this one (default: source)
    // New parents, each a step key, an original commit id (→ its rewritten version, or itself
    // when it is not rewritten) or "=<id>" (exactly that commit). Used when !sourceParents.
    std::vector<std::string> parents;
    bool sourceParents = true;       // the source's own parents, mapped
    std::optional<std::string> message;
    bool messageEdited = false;      // the user typed the message: a dropped head pick still uses it
    std::optional<Person> author;
    std::optional<std::string> tree; // fixed resulting tree
    // Apply only these paths of the source's change (empty = all).
    std::vector<std::string> onlyPaths;
    // Files set in the result (bytes; nullopt = removed), e.g. working tree files absorbed
    // into the commit. Blobs go to the in-memory store like everything else.
    std::vector<std::pair<std::string, std::optional<std::string>>> setFiles;
    // Submodules set in the result: the path and the commit id (hex) the gitlink points at.
    std::vector<std::pair<std::string, std::string>> setGitlinks;
    bool forceNew = false;   // a new commit even when nothing changed (duplicates)
    bool mapSource = true;   // the result replaces the source (children and branches follow it)
    // Squash only: the previous step's commit is finished first (a ref can point at it) and this
    // step amends it, as `git rebase -i` does for a squash/fixup after an update-ref, exec or break
    // row. The amended commit keeps that commit's parents and author; this step's key names it.
    bool amend = false;
    // Squash only: how the source's message joins the amended commit's after a dropped head pick
    // (squash: appended; fixup: not used; fixup -C/-c: replaces it).
    enum class Fold { Fixup, Squash, UseSource };
    Fold fold = Fold::Fixup;
    bool foldEdit = false;   // UseSource only: fixup -c (git opens an editor), not fixup -C
    // Merge only, as `git rebase -i --rebase-merges` merges: parents after the first that are
    // already in the history of the first or of another parent are left out, and with none left
    // the step makes no commit (its key names the first parent). With `source` and the parents it
    // had (and no forceNew/message/author), the original merge is reused (Git fast-forwards).
    bool gitMerge = false;
    // Pick only, as `git revert`: the inverse of the source's change (source → its first parent)
    // on the new parents (`onlyPaths` is not used). The commit gets the current user as author
    // (not the source's).
    bool revert = false;
    // Revert only: side B is this tree instead of the source's first parent's (a revert of part
    // of the source's change: the source with that part taken out).
    std::optional<std::string> revertTree;
    bool operator==(const Step&) const = default;
};

enum class Choice { Ours, Theirs, Base, File, Delete };

// A decision for one non-text conflict (§4.10 pre-flight). Ours = the side the commit is
// replayed onto (side A), Theirs = the replayed commit (side B).
struct Resolution {
    Choice choice = Choice::Theirs;
    std::string file;                       // Choice::File: content taken from this path on disk
    std::optional<std::uint32_t> mode;      // mode conflicts: the mode to keep
    bool operator==(const Resolution&) const = default;
};

struct NonTextConflict {
    std::string step;       // step key
    std::string commit;     // replayed commit
    std::string subject;
    std::string path;
    std::string kind;       // binary, modify/delete, add/add, mode, symlink, submodule, rename, filtered, opt-out
    bool hasBase = false;
    bool hasOurs = false;
    bool hasTheirs = false;
    std::uint32_t oursMode = 0;
    std::uint32_t theirsMode = 0;
    std::string oursPath;   // renames: where each side moved the file
    std::string theirsPath;
    static std::string key(const std::string& step, const std::string& path) { return step + "\n" + path; }
};

// Commits whose replayed change adds nothing although the originals changed something (Git's
// "becomes empty"; commits that were empty to begin with are always kept).
enum class Emptied {
    Keep,  // a pick that becomes empty is kept as an empty commit (git rebase --empty=keep)
    Drop,  // a pick that becomes empty is left out; what came after goes onto its parent (--empty=drop).
           // A fixup/squash that adds nothing to its group is left out too: no message, no report.
    Ask,   // computed as Keep; Result::becameEmpty lists the picks for the caller to ask (--empty=stop)
    // A squash/fixup group that becomes empty is kept in every mode: git stops, and `--continue`
    // keeps an empty commit. A member that adds nothing is amended in as usual in Keep and Ask.
};

struct Plan {
    std::vector<Step> steps;
    // Original commits left out: whatever pointed at them (children, branches) goes to their
    // first parent's replacement.
    std::vector<std::string> dropped;
    std::map<std::string, Resolution> resolutions; // NonTextConflict::key(step, path) → decision
    std::string reflogMessage = "ggui: rewrite";
    std::string rewriteKind = "rebase";   // post-rewrite argument: "rebase" or "amend"
    bool rebaseLike = false;              // run pre-rebase with `upstream`
    std::string upstream;
    // Extra refs to create or move to a step's result ("refs/heads/x" → step key, or "=<id>"
    // for exactly that commit).
    std::map<std::string, std::string> refsToSteps;
    // Commits already replaced outside the plan (original → existing commit), e.g. HEAD after
    // `git commit --amend`: children and branches of the original follow the replacement.
    std::map<std::string, std::string> replaced;
    // Parents that other steps get instead of an original commit (original → step key), for
    // inserting a commit between a commit and its children. Branches are not affected.
    std::map<std::string, std::string> parentRedirect;
    // Detach HEAD at a step's result (a step key or "=<id>"; "" = no): duplicates are checked
    // out as detached copies.
    std::string detachHeadAt;
    // Leave HEAD where it is even if its commit is rewritten (copies, duplicates).
    bool keepHead = false;
    // Do not move local branches either (copies).
    bool keepBranches = false;
    // The working tree keeps its files when HEAD moves (only the index follows HEAD): what the
    // rewrite takes out of HEAD's history stays as uncommitted changes ("uncommit").
    bool keepWorktree = false;
    // New commits keep their source commit's committer date (`git rebase
    // --committer-date-is-author-date` keeps the author date instead; this keeps the original
    // committer date). Default: now.
    bool keepCommitterDate = false;
    Emptied emptied = Emptied::Keep;
    // Post-rewrite also lists commits replayed as they were (old = new), as `git rebase -i` does
    // for the picks it fast-forwards, except `unreported` ones (the leading picks Git skips).
    bool reportUnchanged = false;
    std::set<std::string> unreported;
    bool operator==(const Plan&) const = default;
};

struct RefMove {
    std::string ref;
    std::string oldId;       // "" = created
    std::string newId;
    bool otherWorktree = false; // a branch checked out in another worktree
};

struct BecameEmpty {
    std::string step;       // step key (the step that starts the commit)
    std::string commit;     // its source commit ("" for an amending step)
    std::string subject;
    bool dropped = false;   // Emptied::Drop: left out (the step's key names its parent)
    bool group = false;     // a squash/fixup group: always kept, whatever the mode
};

struct Result {
    bool ok = false;
    std::string error;
    std::vector<NonTextConflict> unresolved;         // pre-flight needed (nothing may be applied)
    std::map<std::string, std::string> mapping;      // original → new, rewritten commits only
    // What `post-rewrite` and the journal get, as Git reports it: like `mapping`, except that
    // squashed commits map to the commit they were squashed into, dropped empty commits to the
    // commit they would have gone onto, and (Plan::reportUnchanged) unchanged commits to themselves.
    std::map<std::string, std::string> rewritten;
    std::map<std::string, std::string> steps;        // step key → new commit
    std::vector<RefMove> moves;
    // Keep refs of rewritten commits: apply() deletes refs/gg/keep/<id> for each id in keepDeleted
    // (with the ref moves), and keepExtra holds the commits that replace them (the mapping's value:
    // for a dropped commit its replacement parent). The caller that owns the OperationRecorder gives
    // keepExtra to OperationRecorder::setKeepExtra, so maintenance keeps them when nothing reaches them.
    std::vector<std::string> keepDeleted;
    std::vector<std::string> keepExtra;
    // New commits with first-class conflicts their original commits (the commit and any squashed
    // into it) did not have; conflicts carried along from the originals do not count.
    std::vector<std::string> conflicted;
    std::vector<std::string> resolved;               // new commits whose originals' conflicts are gone
    std::vector<std::string> published;              // rewritten originals already on a remote
    std::vector<BecameEmpty> becameEmpty;            // in step order
    // A squash/fixup group whose head pick was dropped: git's editor text, by the dropped head's step
    // key. Only for a group where git opens an editor (squash, fixup -c).
    std::map<std::string, std::string> droppedHeadTemplates;
    std::string headBefore;                          // this worktree's HEAD commit
    std::string headAfter;
    // Set by apply(): signed originals whose replacement has no signature (commit.gpgSign is off). With
    // commit.gpgSign on, apply() signs the new commits, so their ids change.
    size_t lostSignatures = 0;
    std::string signatureWarning() const
    {
        return lostSignatures == 0 ? std::string()
                                   : std::to_string(lostSignatures) + " rewritten commit(s) lost their signature: commit.gpgSign is off.";
    }
    bool changed() const { return !mapping.empty() || !moves.empty(); }
};

class Rewriter {
public:
    // Opens its own repository instance with an in-memory object store on top.
    explicit Rewriter(const std::filesystem::path& repoDir);
    ~Rewriter();
    Rewriter(const Rewriter&) = delete;
    Rewriter& operator=(const Rewriter&) = delete;

    // Builds every commit in memory. With unresolved non-text conflicts the result lists them
    // (provisional choices let later steps be computed) and is not applicable. Throws
    // gg::Cancelled when `cancel` is set between steps.
    Result compute(const Plan& plan, const gg::CancelToken& cancel = gg::CancelToken::none());
    // The rewriter's repository instance, whose object store holds the computed objects (same
    // thread only): reading the new commits' trees and files before (or instead of) applying.
    git_repository* repository();
    // Writes the computed rewrite (see the file comment). False with `error` on failure, in
    // which case refs, HEAD, index and working tree are unchanged. Throws gg::Cancelled when
    // `cancel` is set before the refs change (the same state then). After that point the
    // token is not checked: the rewrite always finishes.
    bool apply(const Plan& plan, Result& result, std::string& error, const gg::CancelToken& cancel = gg::CancelToken::none());

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};

// Test hook: how many times compute() started in this process (all threads).
std::uint64_t computeCount();

// Commits to replay when `changed` are rewritten: every commit reachable from a local branch
// (or the detached HEAD) or kept by a keep ref that has one of them as an ancestor, `changed`
// included, parents first.
std::vector<std::string> descendants(git_repository* repo, const std::vector<std::string>& changed);

// The commits a rebase of `tip` onto `dest` moves: reachable from `tip`, not from `dest`
// (`dest..tip`), parents first. Empty when `dest` already contains `tip`.
std::vector<std::string> rangeToMove(git_repository* repo, const std::string& tip, const std::string& dest);

// A Plan that replays `changed` and their descendants with the given per-commit edits.
Plan replayPlan(git_repository* repo, const std::vector<std::string>& changed);

// A plan cut down to the commits on HEAD's history path (HEAD's ancestors inside the plan).
// The steps of other commits leave the plan: `leftOut` counts them and `branches` lists the
// local branches (full names) whose tip is one of them. Those commits get no replacement, so
// their branches and kept refs stay where they are.
struct HeadPath {
    Plan plan;
    size_t leftOut = 0;
    std::vector<std::string> branches;
};

// nullopt when HEAD is unborn or outside the plan, when no step is off the path, or when the
// cut is not safe: an off-path step is not a plain step, a dropped commit is off the path,
// a remaining step or redirect names a removed step, or keepBranches or keepHead is set.
std::optional<HeadPath> headPathPlan(git_repository* repo, const Plan& plan);

// A tree with a unified patch (old → new, as `git diff` writes it) applied to it.
std::string applyPatchToTree(git_repository* repo, const std::string& tree, const std::string& patch);
// ggui's patch of some lines of one file (the patch builder's output) as a plain change of the
// file where it is in the tree it applies to: at its old path (`atOld`, the parent's tree) or at
// its new one. Moving lines never moves the file's rename or mode change.
std::string contentPatch(const std::string& patch, bool atOld);
// A contentPatch() in the other direction (new → old).
std::string reversePatch(const std::string& patch);

// A new empty commit inserted before or after `at` (its descendants rebased onto it). When
// nothing comes after `at`, the branches (and a detached HEAD) at it advance to the new commit.
// The step key of the new commit is "inserted".
Plan insertPlan(git_repository* repo, const std::string& at, bool before, const std::string& message);

// The commit message editor's template for a squash group, as Git writes it. `base` is the message
// of the commit the group amends. Each member has its message and its fold kind.
std::string squashTemplate(const std::string& base, const std::vector<std::pair<std::string, Step::Fold>>& members);

// A message cleaned as Git does after its editor (cleanup=strip): comment lines out, trailing
// spaces off, blank lines collapsed, none at the start, one newline at the end.
std::string cleanupMessage(std::string_view text);

} // namespace gg::rewrite
