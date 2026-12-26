#include "shell/Actions.hpp"

#include "shell/App.hpp"
#include "shell/Dialogs.hpp"
#include "shell/Session.hpp"

#include <libgg/Conflicts.hpp>
#include <libgg/EditSession.hpp>
#include <libgg/Git2.hpp>
#include <libgg/Files.hpp>
#include <libgg/Ignore.hpp>
#include <libgg/Keep.hpp>
#include <libgg/Outgoing.hpp>
#include <libgg/Markers.hpp>
#include <libgg/NativeRebase.hpp>
#include <libgg/NewCommit.hpp>
#include <libgg/Rewrite.hpp>
#include <libgg/Undo.hpp>
#include <libgg/Worktrees.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <optional>
#include <string_view>
#include <map>
#include <set>
#include <sstream>

namespace ggui {

namespace fs = std::filesystem;
using core::MutationContext;
using core::MutationError;
using core::Outcome;
using core::SubmoduleSync;

// A plain pathspec is a pattern: `a[1].txt` also matches `a1.txt`.
static std::string literalPath(const std::string& path)
{
    return ":(literal)" + path;
}

static std::vector<std::string> withPath(std::vector<std::string> args, const std::string& path)
{
    args.emplace_back("--");
    args.push_back(literalPath(path));
    return args;
}

void gitWithPaths(MutationContext& ctx, std::vector<std::string> args, const std::vector<std::string>& paths)
{
    if (paths.empty())
        return; // without a path git acts on all files
    args.emplace_back("--pathspec-from-file=-");
    args.emplace_back("--pathspec-file-nul");
    std::string input;
    for (const auto& p : paths)
        input += literalPath(p) + '\0';
    ctx.git(std::move(args), std::move(input));
}

void cleanPaths(MutationContext& ctx, const std::vector<std::string>& paths)
{
    constexpr size_t kBatchBytes = 16000; // half of the Windows limit: quotes make the command line longer
    for (size_t i = 0; i < paths.size();) {
        std::vector<std::string> args{"clean", "-f", "-q", "--"};
        for (size_t bytes = 0; i < paths.size() && (bytes == 0 || bytes + paths[i].size() < kBatchBytes); ++i) {
            args.push_back(literalPath(paths[i]));
            bytes += args.back().size() + 3;
        }
        ctx.git(std::move(args));
    }
}

// A cancelled `git mergetool` does not delete its temporary files. Keep them out of the working tree.
static std::vector<std::string> mergeToolArgs(const std::string& path)
{
    return withPath({"-c", "mergetool.writeToTemp=true", "mergetool", "-y"}, path);
}

// Git rejects a batched update-ref with the same ref twice. Keeps the first of each name.
static std::string deleteCommands(const std::vector<std::string>& refs, const std::string& prefix)
{
    std::set<std::string> seen;
    std::string commands;
    for (const auto& r : refs)
        if (seen.insert(r).second)
            commands += "delete " + prefix + r + "\n";
    return commands;
}

// The push option for submodules (GG-22); empty without a .gitmodules file, so other repositories push as before.
// "on-demand" pushes the submodules first, then the main repository.
static std::string pushRecurseOption(const MutationContext& ctx)
{
    std::error_code ec;
    if (!fs::exists(ctx.cwd() / ".gitmodules", ec))
        return {};
    return "--recurse-submodules=on-demand";
}

// The first line of a git error, for a short message.
std::string firstLineOf(const std::string& text)
{
    const auto lines = gg::splitLines(text);
    return lines.empty() ? text : lines.front();
}

// "<7-hex short id> <first line of the message>", for conflict-side labels (CONF-SIDE-LABELS).
std::string commitLabel(git_repository* repo, const git_oid& id)
{
    gg::git2::Commit c = gg::git2::lookupCommit(repo, id);
    const std::string message = gg::git2::commitMessage(c.get());
    return gg::git2::toHex(id).substr(0, 7) + " " + message.substr(0, message.find('\n'));
}

// Reads a "<oid>[...]\n" ref file (MERGE_HEAD, CHERRY_PICK_HEAD, REVERT_HEAD, REBASE_HEAD) and
// labels the commit it names, or empty when absent/unreadable.
std::string headFileLabel(git_repository* repo, const fs::path& gitDir, const char* name)
{
    std::error_code ec;
    if (!fs::exists(gitDir / name, ec))
        return {};
    std::ifstream f(gitDir / name, std::ios::binary);
    std::string line;
    std::getline(f, line);
    line = gg::trim(line);
    const auto id = gg::git2::fromHex(line);
    if (!id)
        return {};
    return commitLabel(repo, *id);
}

Actions::Actions(Session& session) : m_session(session) { }

std::string Actions::busy() const { return m_session.engine().busyLabel(); }

std::string Actions::busyTooltip() const
{
    const std::string b = busy();
    return b.empty() ? std::string() : "Busy: " + b;
}

core::RequestId Actions::run(std::string label, std::function<void(MutationContext&)> fn, Callback done, bool network,
    bool journal, bool refreshAfter, bool createsCommits)
{
    core::MutationSpec spec;
    spec.label = std::move(label);
    spec.run = std::move(fn);
    spec.network = network;
    spec.journal = journal;
    spec.refreshAfter = refreshAfter;
    spec.createsCommits = createsCommits;
    spec.submodulesAutoUpdate = m_session.app().settings().data().submodulesAutoUpdate;
    spec.submodulesAutoInit = m_session.app().settings().data().submodulesAutoInit;
    const core::RequestId id = m_session.engine().mutate(std::move(spec));
    if (network)
        m_networkRuns.insert(id);
    if (done)
        m_callbacks[id] = std::move(done);
    return id;
}

void Actions::onFinished(const core::MutationFinishedEvent& event)
{
    if (m_networkRuns.erase(event.request))
        m_session.markRemoteTagsStale();
    if (!event.journalError.empty())
        m_session.app().notify(App::Notice::Warning, "Undo journal",
            "\"" + event.label + "\" was not recorded, so Undo cannot restore it: " + event.journalError);
    // For every action, also those with a done callback.
    if (event.outcome == Outcome::Ok && !event.warning.empty())
        m_session.app().notify(App::Notice::Warning, event.label, event.warning);
    auto it = m_callbacks.find(event.request);
    if (it != m_callbacks.end()) {
        Callback cb = std::move(it->second);
        m_callbacks.erase(it);
        cb(event);
        return;
    }
    handleDefault(event);
}

void Actions::handleDefault(const core::MutationFinishedEvent& event)
{
    switch (event.outcome) {
    case Outcome::Ok:
    case Outcome::Cancelled:
        return;
    default:
        m_session.app().showError(event.label, event.detail.empty() ? event.message : event.detail);
    }
}

// ---- files ---------------------------------------------------------------------------------------

void Actions::stage(const std::vector<std::string>& paths)
{
    run("stage " + std::to_string(paths.size()) + " file(s)",
        [paths](MutationContext& ctx) { gitWithPaths(ctx, {"add", "-A"}, paths); });
}

void Actions::unstage(const std::vector<std::string>& paths)
{
    const bool unborn = m_session.snapshot()->headUnborn;
    run("unstage " + std::to_string(paths.size()) + " file(s)", [paths, unborn](MutationContext& ctx) {
        if (unborn)
            gitWithPaths(ctx, {"rm", "--cached", "-f", "-q", "-r"}, paths); // -f: also when the file changed after staging
        else
            gitWithPaths(ctx, {"restore", "--staged"}, paths);
    });
}

void Actions::discard(const std::vector<std::string>& tracked, const std::vector<std::string>& untracked,
    const std::vector<StagedDiscard>& staged, const std::vector<SubmoduleDiscard>& submodules)
{
    auto done = [this](const core::MutationFinishedEvent& e) {
        if (e.outcome == Outcome::Ok && !e.message.empty())
            m_session.app().notify(App::Notice::Warning, "Discard changes", e.message);
        else
            handleDefault(e);
    };
    run("discard changes", [tracked, untracked, staged, submodules](MutationContext& ctx) {
        if (!tracked.empty())
            gitWithPaths(ctx, {"restore", "--worktree"}, tracked);
        // Fully staged files: new paths leave the index and disk, the rest (and renames' old
        // paths) come back from HEAD in both places.
        std::vector<std::string> remove, restore;
        for (const auto& s : staged) {
            if (s.remove)
                remove.push_back(s.path);
            else
                restore.push_back(s.path);
            if (!s.oldPath.empty())
                restore.push_back(s.oldPath);
        }
        if (!remove.empty())
            gitWithPaths(ctx, {"rm", "-f", "-q"}, remove);
        if (!restore.empty())
            gitWithPaths(ctx, {"restore", "--staged", "--worktree", "--source=HEAD"}, restore);
        if (!untracked.empty())
            cleanPaths(ctx, untracked);
        // Submodules: `restore` does not move their HEAD, so `submodule update` does. It runs after
        // the steps above (a deleted submodule needs its restored .gitmodules entry).
        for (const auto& m : submodules) {
            const bool added = m.staged && (m.kind == core::ChangeKind::Added || m.kind == core::ChangeKind::Copied);
            const bool deleted = m.staged && m.kind == core::ChangeKind::Deleted;
            if (added) {
                ctx.git({"rm", "-f", "-q", "--", literalPath(m.path)});
                continue;
            }
            if (m.staged)
                ctx.git({"restore", "--staged", "--source=HEAD", "--", literalPath(m.path)});
            if (deleted) {
                const auto r = ctx.gitMayFail({"submodule", "update", "--init", "--checkout", "--force", "--recursive", "--", literalPath(m.path)});
                if (!r.ok())
                    ctx.info = "Submodule " + m.path + " was not checked out again: " + firstLineOf(r.message());
                continue;
            }
            // A submodule that is not populated has nothing to reset.
            if (!fs::exists(ctx.cwd() / m.path / ".git"))
                continue;
            ctx.git({"submodule", "update", "--checkout", "--force", "--recursive", "--", literalPath(m.path)});
            if (m.clean)
                ctx.git({"-C", m.path, "clean", "-fd", "-q"});
        }
    }, done);
}

void Actions::stageAll()
{
    run("stage all", [](MutationContext& ctx) { ctx.git({"add", "-A"}); });
}

void Actions::unstageAll()
{
    const bool unborn = m_session.snapshot()->headUnborn;
    run("unstage all", [unborn](MutationContext& ctx) {
        if (unborn)
            ctx.git({"rm", "--cached", "-f", "-r", "-q", "."});
        else
            ctx.git({"reset", "-q"});
    });
}

void Actions::stageModified()
{
    run("stage all modified", [](MutationContext& ctx) { ctx.git({"add", "-u"}); });
}

void Actions::intentToAdd(const std::vector<std::string>& paths)
{
    run("intent to add", [paths](MutationContext& ctx) { gitWithPaths(ctx, {"add", "-N"}, paths); });
}

void Actions::addIgnore(const std::vector<std::string>& lines, bool exclude)
{
    run(
        exclude ? "add to .git/info/exclude" : "add to .gitignore",
        [lines, exclude](MutationContext& ctx) {
            const fs::path gitDir = exclude ? fs::path(git_repository_commondir(ctx.repo())) : fs::path();
            const fs::path file = exclude ? gitDir / "info" / "exclude" : ctx.cwd() / ".gitignore";
            std::error_code ec;
            gg::ignore::addLines(file, lines, gitDir, ec);
            if (ec)
                throw MutationError{Outcome::Failed, "cannot write " + file.string() + ": " + ec.message(), {}};
        },
        {}, false, false);
}

void Actions::markResolved(const std::vector<std::string>& paths)
{
    run("mark resolved", [paths](MutationContext& ctx) {
        // First-class conflicts may only be marked resolved once no region is left (§4.10).
        for (const auto& p : paths) {
            std::ifstream f(ctx.cwd() / p, std::ios::binary);
            std::ostringstream ss;
            ss << f.rdbuf();
            if (gg::markers::isConflicted(ss.str()))
                throw MutationError{Outcome::Refused, p + " still contains conflict regions", {}};
        }
        gitWithPaths(ctx, {"add"}, paths);
    });
}

void Actions::deleteFiles(const std::vector<std::string>& paths)
{
    run("delete " + std::to_string(paths.size()) + " file(s)", [paths](MutationContext& ctx) {
        for (const auto& p : paths) {
            std::error_code ec;
            fs::remove(ctx.cwd() / p, ec);
            if (ec)
                throw MutationError{Outcome::Failed, "cannot delete " + p + ": " + ec.message(), {}};
        }
    });
}

void Actions::applyPatch(const std::string& label, const std::string& patch, bool cached, bool reverse, Callback done)
{
    run(label,
        [patch, cached, reverse](MutationContext& ctx) {
            std::vector<std::string> args{"apply", "--whitespace=nowarn"};
            if (cached)
                args.emplace_back("--cached");
            if (reverse)
                args.emplace_back("-R");
            args.emplace_back("-");
            ctx.git(args, patch);
        },
        std::move(done));
}

// ---- commits -------------------------------------------------------------------------------------

void Actions::commit(const std::string& message, bool noVerify, CommitMode mode, const std::vector<std::string>& selected,
    Callback done)
{
    run("commit",
        [message, noVerify, mode, selected](MutationContext& ctx) {
            if (mode == CommitMode::StageSelected && !selected.empty())
                gitWithPaths(ctx, {"add", "-A"}, selected);
            std::vector<std::string> args{"commit", "-q", "-F", "-"};
            if (mode == CommitMode::StageAllTracked)
                args.emplace_back("-a");
            if (noVerify)
                args.emplace_back("--no-verify");
            ctx.git(args, message);
            ctx.result = gg::trim(ctx.git({"rev-parse", "HEAD"}).out);
        },
        std::move(done), false, true, true, true);
}

// Commits only the working tree's own changes (unstaged tracked edits and untracked files), leaving
// the staged changes staged. The commit is made from a temporary index A (HEAD + the unstaged patch
// + untracked files) through GIT_INDEX_FILE, so hooks and an unborn HEAD behave as for any commit.
// The new real index is then built in a second temporary index B (the new HEAD + the staged patch)
// and renamed over the real one; if the staged patch cannot be replayed, HEAD is put back.
void Actions::commitWorktree(const std::string& message, Callback done)
{
    run("commit working tree",
        [message](MutationContext& ctx) {
            const fs::path gitDir = fs::absolute(git_repository_path(ctx.repo()));
            if (fs::exists(gitDir / "MERGE_HEAD"))
                throw MutationError{Outcome::Refused, "Finish the merge first: use the Commit dialog", {}};
            const fs::path indexA = gitDir / "gg-commit-index-a";
            const fs::path indexB = gitDir / "gg-commit-index-b";
            struct Cleanup {
                fs::path a, b;
                ~Cleanup()
                {
                    std::error_code ec;
                    fs::remove(a, ec);
                    fs::remove(b, ec);
                }
            } cleanup{indexA, indexB};
            std::error_code ec;
            fs::remove(indexA, ec);
            fs::remove(indexB, ec);
            const std::string oldHead = gg::trim(ctx.gitMayFail({"rev-parse", "-q", "--verify", "HEAD"}).out);
            auto diffOf = [&](bool cached) {
                std::vector<std::string> args{"diff", "--binary", "--no-renames", "--no-ext-diff", "--no-textconv",
                    "--src-prefix=a/", "--dst-prefix=b/"};
                if (cached)
                    args.insert(args.begin() + 1, "--cached");
                return ctx.git(args).out;
            };
            const std::string staged = diffOf(true);
            const std::string unstaged = diffOf(false);
            const std::string untracked = ctx.git({"ls-files", "--others", "--exclude-standard", "-z"}).out;
            auto useIndex = [&](const fs::path& f) {
                ctx.env.erase(std::remove_if(ctx.env.begin(), ctx.env.end(),
                                  [](const auto& e) { return e.first == "GIT_INDEX_FILE"; }),
                    ctx.env.end());
                ctx.env.emplace_back("GIT_INDEX_FILE", f.string());
            };
            auto resetTo = [&](const std::string& head) {
                ctx.git(head.empty() ? std::vector<std::string>{"read-tree", "--empty"}
                                     : std::vector<std::string>{"read-tree", head});
            };
            useIndex(indexA);
            resetTo(oldHead);
            if (!unstaged.empty()) {
                const auto r = ctx.gitMayFail({"apply", "--cached", "--binary", "--whitespace=nowarn", "-"}, unstaged);
                if (!r.ok())
                    throw MutationError{Outcome::Refused,
                        "The unstaged changes of a file that is also staged do not apply on HEAD; stage or commit that "
                        "file first",
                        r.err};
            }
            if (!untracked.empty())
                ctx.git({"--literal-pathspecs", "add", "-A", "--pathspec-from-file=-", "--pathspec-file-nul"}, untracked);
            ctx.git({"commit", "-q", "-F", "-"}, message);
            const std::string newHead = gg::trim(ctx.git({"rev-parse", "HEAD"}).out);
            useIndex(indexB);
            resetTo("HEAD");
            bool ok = true;
            if (!staged.empty()) {
                ok = ctx.gitMayFail({"apply", "--cached", "--binary", "--whitespace=nowarn", "-"}, staged).ok();
                if (!ok) {
                    resetTo("HEAD");
                    ok = ctx.gitMayFail({"apply", "--cached", "--3way", "-"}, staged).ok();
                }
            }
            ctx.env.pop_back();
            if (!ok) {
                ctx.git(oldHead.empty() ? std::vector<std::string>{"update-ref", "-d", "HEAD"}
                                        : std::vector<std::string>{"update-ref", "HEAD", oldHead});
                throw MutationError{Outcome::Refused,
                    "The staged changes cannot be kept staged on top of the new commit; nothing was committed", {}};
            }
            std::error_code renameEc;
            fs::rename(indexB, gitDir / "index", renameEc);
            if (renameEc) {
                const std::string subject = message.substr(0, message.find('\n'));
                // The popup shows the detail when it is set, so the detail holds the full text.
                const std::string text = "The commit " + newHead.substr(0, 7) + " \"" + subject +
                    "\" was made, but the index was not updated, so the changes look reverted. Run \"git reset\" "
                    "to fix the index.";
                throw MutationError{Outcome::Failed, text, text + " (" + renameEc.message() + ")"};
            }
            ctx.result = newHead;
        },
        std::move(done), false, true, true, true);
}

namespace {

fs::path editSessionFile(MutationContext& ctx)
{
    return gg::edit::sessionFile(git_repository_path(ctx.repo()), git_repository_commondir(ctx.repo()));
}

} // namespace

void Actions::amend(const std::string& message, bool noVerify, bool messageOnly, Callback done,
    std::function<void()> declined, StageStep stage)
{
    // Like every rewrite: what would be rewritten (HEAD and its descendants) and is already on a
    // remote is found first (in memory, nothing written), and asked about.
    auto published = std::make_shared<size_t>(0);
    run(
        std::string(messageOnly ? "reword HEAD" : "amend") + " (preparing)",
        [published](MutationContext& ctx) {
            const std::string head = gg::trim(ctx.git({"rev-parse", "HEAD"}).out);
            gg::rewrite::Plan plan = gg::rewrite::replayPlan(ctx.repo(), {head});
            for (auto& st : plan.steps)
                if (st.source == head)
                    st.message = "amend preflight\n"; // HEAD counts as rewritten
            plan.keepHead = true;
            gg::rewrite::Rewriter rewriter(ctx.cwd());
            *published = rewriter.compute(plan).published.size();
        },
        [this, published, message, noVerify, messageOnly, done = std::move(done), declined = std::move(declined),
            stage = std::move(stage)](const core::MutationFinishedEvent& e) mutable {
            // A failed look goes on to the real amend, which reports its own error.
            if (e.outcome != Outcome::Ok || *published == 0) {
                amendNow(message, noVerify, messageOnly, std::move(done), std::move(stage));
                return;
            }
            Form f;
            f.title = "Rewrite published history?";
            f.message = std::to_string(*published) + " of the rewritten commits are already on a remote. "
                                                     "Rewriting them makes your branch diverge from it.\n\nContinue?";
            f.buttons.push_back({"Rewrite", [this, message, noVerify, messageOnly, done, stage](Form&) {
                                     amendNow(message, noVerify, messageOnly, done, stage);
                                 }});
            f.buttons.back().danger = true;
            f.buttons.push_back({"Cancel", [declined](Form&) {
                                     if (declined)
                                         declined();
                                 }});
            m_session.app().dialogs().open(std::move(f));
        },
        false, false, false);
}

void dropAmendedKeep(MutationContext& ctx, const std::string& before)
{
    if (before.empty() || !gg::native::rebaseIdentity(ctx.repo()).empty())
        return;
    const std::string after = gg::trim(ctx.git({"rev-parse", "HEAD"}).out);
    if (after == before)
        return;
    const auto kept = gg::keep::read(ctx.repo());
    if (std::find(kept.begin(), kept.end(), before) != kept.end())
        ctx.gitMayFail({"update-ref", "-d", gg::keep::refName(before), before}); // not fatal: the commit exists
}

void Actions::rewordHead(const std::string& message, std::function<void()> saved)
{
    amend(message, false, true, [this, saved = std::move(saved)](const core::MutationFinishedEvent& e) {
        if (e.outcome == Outcome::Ok) {
            saved();
            if (!e.message.empty())
                m_session.app().notify(App::Notice::Warning, "reword HEAD", e.message);
        }
        handleDefault(e);
    });
}

void Actions::squashIntoHead(bool untracked)
{
    // The status on screen can be old: the mutation reads the index itself.
    amend({}, false, false, {}, {}, [untracked](MutationContext& ctx) {
        if (ctx.gitMayFail({"diff", "--cached", "--quiet"}).ok()) {
            ctx.git({"add", untracked ? "-A" : "-u"});
        } else if (untracked) {
            std::istringstream out(ctx.git({"ls-files", "-z", "--others", "--exclude-standard"}).out);
            std::vector<std::string> paths;
            for (std::string path; std::getline(out, path, '\0');)
                paths.push_back(path);
            // An `add -A` with no path stages every file.
            if (!paths.empty())
                gitWithPaths(ctx, {"add", "-A"}, paths);
        }
    });
}

void Actions::amendResolution()
{
    const auto st = m_session.status();
    if (!st)
        return;
    std::vector<std::string> paths;
    for (const auto& e : st->unstaged)
        if (std::find(st->headConflicts.begin(), st->headConflicts.end(), e.path) != st->headConflicts.end())
            paths.push_back(e.path);
    // An `add -A` with no path stages every file.
    StageStep stage;
    if (!paths.empty())
        stage = [paths](MutationContext& ctx) { gitWithPaths(ctx, {"add", "-A"}, paths); };
    amend({}, false, false, {}, {}, std::move(stage));
}

void Actions::amendNow(const std::string& message, bool noVerify, bool messageOnly, Callback done, StageStep stage)
{
    const std::string label = messageOnly ? "reword HEAD" : "amend";
    if (!done)
        done = [this, label](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::Ok && !e.message.empty())
                m_session.app().notify(App::Notice::Warning, label, e.message);
            else
                handleDefault(e);
        };
    run(label,
        [message, noVerify, messageOnly, stage = std::move(stage)](MutationContext& ctx) {
            std::vector<std::string> args{"commit", "-q", "--amend", "--allow-empty"};
            if (messageOnly)
                args.emplace_back("--only");
            if (message.empty()) {
                args.emplace_back("--no-edit");
                args.emplace_back("--allow-empty-message");
            } else {
                args.emplace_back("-F");
                args.emplace_back("-");
            }
            if (noVerify)
                args.emplace_back("--no-verify");
            const std::string before = gg::trim(ctx.git({"rev-parse", "HEAD"}).out);
            if (stage) {
                // write-tree fails with unmerged entries: then there is no tree to put back.
                const auto index = ctx.gitMayFail({"write-tree"});
                if (index.ok())
                    ctx.rollback.push_back([before, tree = gg::trim(index.out)](MutationContext& c) {
                        // After a new commit, the old index shows its changes as reverted.
                        if (gg::trim(c.gitMayFail({"rev-parse", "HEAD"}).out) != before)
                            return std::string();
                        const auto r = c.gitMayFail({"read-tree", tree});
                        return r.ok() ? std::string() : r.message();
                    });
                stage(ctx);
            }
            // Descendants of the amended commit (an edited commit in the middle of a stack, a
            // conflicted commit, …) are restacked onto it, all or nothing: the restack is first
            // computed in memory with the index as the new tree, so one that cannot be done
            // refuses before the commit (and its hooks) run. Should it still fail afterwards (a
            // hook changed the commit), HEAD goes back to the original commit. All of it is one
            // operation, undone in one step.
            // An amend always restacks the descendants and never asks for a scope (GG-48). The edit
            // session follows the amended commit: without the restack it points outside its branch.
            const auto desc = gg::rewrite::descendants(ctx.repo(), {before});
            if (desc.size() > 1) {
                gg::rewrite::Plan pre = gg::rewrite::replayPlan(ctx.repo(), {before});
                for (auto& st : pre.steps)
                    if (st.source == before) {
                        const auto tree = ctx.gitMayFail({"write-tree"});
                        if (!messageOnly && tree.ok())
                            st.tree = gg::trim(tree.out);
                        if (!message.empty())
                            st.message = message.back() == '\n' ? message : message + "\n";
                    }
                pre.keepHead = true;
                gg::rewrite::Rewriter rewriter(ctx.cwd());
                const gg::rewrite::Result r = rewriter.compute(pre);
                if (!r.unresolved.empty()) {
                    const auto& u = r.unresolved.front();
                    const std::string error = "restacking " + u.commit.substr(0, 10) + " would give a " + u.kind
                        + " conflict in " + u.path;
                    throw MutationError{Outcome::Refused, "cannot amend: " + error, error};
                }
                if (!r.ok)
                    throw MutationError{Outcome::Refused, "cannot amend: restacking the descendants failed: " + r.error,
                        r.error};
            }
            ctx.git(args, message);
            ctx.result = gg::trim(ctx.git({"rev-parse", "HEAD"}).out);
            if (desc.size() > 1) {
                gg::rewrite::Plan plan;
                for (const auto& c : desc)
                    if (c != before) {
                        gg::rewrite::Step st;
                        st.source = c;
                        plan.steps.push_back(st);
                    }
                plan.replaced[before] = ctx.result;
                plan.reflogMessage = "ggui: amend (rebase descendants)";
                plan.rewriteKind = "amend";
                plan.keepHead = true;
                gg::rewrite::Rewriter rewriter(ctx.cwd());
                gg::rewrite::Result r = rewriter.compute(plan);
                std::string error = r.unresolved.empty() ? r.error : "unresolved non-text conflicts";
                if (!r.ok || !r.unresolved.empty() || !rewriter.apply(plan, r, error)) {
                    ctx.git({"update-ref", "-m", "ggui: amend (rolled back)", "HEAD", before, ctx.result});
                    ctx.result = before;
                    throw MutationError{Outcome::Failed, "amend undone: restacking the descendants failed: " + error,
                        error};
                }
                ctx.keepExtra = r.keepExtra;
                ctx.warning = r.signatureWarning();
                if (!r.conflicted.empty()) {
                    std::string list;
                    for (const auto& id : r.conflicted)
                        list += (list.empty() ? "" : ", ") + id.substr(0, 10);
                    ctx.info = std::to_string(r.conflicted.size()) + " restacked commit(s) now have first-class conflicts: "
                        + list;
                }
            }
            // The amended commit is replaced: a keep ref on it goes with the amend (Undo restores it).
            dropAmendedKeep(ctx, before);
            // An edit session follows the amended commit.
            const fs::path file = editSessionFile(ctx);
            if (auto session = gg::edit::read(file); session && session->commit == before) {
                session->commit = ctx.result;
                (void)gg::edit::write(file, *session); // a session that is not updated stays as it was
            }
        },
        std::move(done), false, true, true, true);
}

void Actions::takeConflictSide(const std::vector<std::string>& paths, int side, int region)
{
    run("take side " + std::to_string(side + 1), [paths, side, region](MutationContext& ctx) {
        for (const auto& p : paths) {
            const fs::path file = ctx.cwd() / p;
            std::string content;
            if (!gg::readFile(file, content))
                throw MutationError{Outcome::Failed, "cannot read " + p, {}};
            const std::string text = gg::markers::takeSide(content, side, region);
            if (const auto ec = gg::writeFileAtomic(file, text))
                throw MutationError{Outcome::Failed, "cannot write " + p + ": " + ec.message(), {}};
        }
    }, {}, false, true);
}

void Actions::mergeToolFirstClass(const std::string& path, int pair)
{
    run("merge tool " + path,
        [path, pair](MutationContext& ctx) {
            // Stages 1–3 from the region terms for sides `pair`/`pair+1`, then git mergetool
            // (which stages the result). If the tool gives up, the index goes back to HEAD for
            // the path. On an N-sided file (N >= 3) success folds the resolved pair into one
            // term and leaves the file a first-class conflict with one side fewer.
            std::string text;
            if (!gg::readFile(ctx.cwd() / path, text))
                throw MutationError{Outcome::Failed, "cannot read " + path, {}};
            gg::markers::Merge m = gg::markers::toMerge(text);
            const int n = static_cast<int>(m.adds.size());
            if (n < 2)
                throw MutationError{Outcome::Refused, "not a conflict; take a side first", {}};
            if (pair < 0 || pair + 1 >= n)
                throw MutationError{Outcome::Refused, "no such pair of sides in this conflict", {}};
            // "<mode> <id> <stage>\t<path>" (ls-files --format needs git 2.38).
            const std::string staged = ctx.git({"ls-files", "-s", "-z", "--", literalPath(path)}).out;
            std::string mode = staged.substr(0, staged.find(' '));
            if (mode.empty())
                mode = "100644"; // not in the index yet
            // `--path` applies the clean filter (core.autocrlf, eol, filters): the working text becomes the stored form.
            auto blob = [&](const std::string& content) {
                return gg::trim(ctx.git({"hash-object", "-w", "--path=" + path, "--stdin"}, content).out);
            };
            const std::string zero(gg::git2::hexSize(gg::git2::oidType(ctx.repo())), '0');
            std::string input = "0 " + zero + "\t" + path + "\n";
            input += mode + " " + blob(m.removes[static_cast<size_t>(pair)]) + " 1\t" + path + "\n";
            input += mode + " " + blob(m.adds[static_cast<size_t>(pair)]) + " 2\t" + path + "\n";
            input += mode + " " + blob(m.adds[static_cast<size_t>(pair) + 1]) + " 3\t" + path + "\n";
            ctx.git({"update-index", "--index-info"}, input);
            const auto r = ctx.gitMayFail(mergeToolArgs(path));
            if (!r.ok()) {
                ctx.gitMayFail({"reset", "-q", "--", literalPath(path)});
                if (n > 2) {
                    // The tool may have written into the working tree file before giving up.
                    std::string now;
                    if (!gg::readFile(ctx.cwd() / path, now) || now != text)
                        (void)gg::writeFileAtomic(ctx.cwd() / path, text); // best effort: the merge tool error is reported
                }
                throw MutationError{Outcome::Failed, r.message(), r.message()};
            }
            if (n > 2) {
                std::string result;
                if (!gg::readFile(ctx.cwd() / path, result))
                    throw MutationError{Outcome::Failed, "cannot read " + path, {}};
                gg::markers::Merge folded = m;
                folded.adds[static_cast<size_t>(pair)] = std::move(result);
                folded.adds.erase(folded.adds.begin() + pair + 1);
                folded.removes.erase(folded.removes.begin() + pair);
                // Surviving sides keep their old labels (the pair just resolved has no single
                // label of its own: it is a merge-tool result, not one side any more).
                auto options = gg::conflicts::writeOptions(ctx.repo(), path);
                options.termLabels = gg::markers::termLabels(text);
                const std::string materialized = gg::markers::materialize(std::move(folded), options);
                if (const auto ec = gg::writeFileAtomic(ctx.cwd() / path, materialized))
                    throw MutationError{Outcome::Failed, "cannot write " + path + ": " + ec.message(), {}};
                ctx.gitMayFail({"reset", "-q", "--", literalPath(path)});
            }
        },
        {}, true, false);
}

void Actions::newCommit(const std::vector<std::string>& parents, bool detach, const std::string& message, const std::string& branch)
{
    run("new commit", [parents, detach, message, branch](MutationContext& ctx) {
        gg::NewCommitOptions opts;
        opts.branch = branch;
        opts.parents = parents;
        opts.detach = detach;
        opts.message = message;
        // A detached commit on HEAD takes the working tree changes: the staged ones, else all of them
        // (untracked files too). Elsewhere the parent's tree is used and `git switch` carries local changes.
        // On HEAD the working tree does not change: Undo and Redo then change the index only, so they keep
        // the files on disk (an untracked file that `add -A` took is untracked again after Undo).
        bool onHead = false;
        if (detach && git_repository_is_bare(ctx.repo()) != 1) {
            const auto head = ctx.gitMayFail({"rev-parse", "-q", "--verify", "HEAD^{commit}"});
            const auto parent = ctx.gitMayFail({"rev-parse", "-q", "--verify", (parents.empty() ? std::string("HEAD") : parents.front()) + "^{commit}"});
            if (head.ok() && parent.ok() && gg::trim(head.out) == gg::trim(parent.out)) {
                if (ctx.gitMayFail({"diff", "--cached", "--quiet"}).ok())
                    ctx.git({"add", "-A"});
                opts.tree = gg::trim(ctx.git({"write-tree"}).out);
                onHead = true;
            }
        }
        const auto result = gg::newCommit(ctx.repo(), opts);
        if (!result.ok)
            throw MutationError{core::classifyFailure(result.error), result.error, result.error};
        ctx.result = result.commit;
        ctx.worktreeFollowsIndex = !onHead;
    }, {}, false, true, true, true);
}

namespace {

// "Expand to index stages on checkout" (§4.10): paths whose committed content (HEAD) holds
// two-sided first-class conflicts get stages 1–3 built from the regions.
void expandConflictStages(MutationContext& ctx)
{
    git_oid head;
    if (git_reference_name_to_id(&head, ctx.repo(), "HEAD") != 0) {
        git_error_clear();
        return;
    }
    gg::conflicts::Cache cache;
    std::string input;
    for (const auto& f : gg::conflicts::commitConflicts(ctx.repo(), head, cache)) {
        if (f.sides != 2)
            continue;
        const std::string spec = "HEAD:" + f.path;
        const std::string text = ctx.git({"cat-file", "blob", spec}).out;
        const std::string mode = gg::trim(ctx.git({"ls-tree", "--format=%(objectmode)", "HEAD", "--", f.path}).out);
        auto blob = [&](const std::string& content) { return gg::trim(ctx.git({"hash-object", "-w", "--stdin"}, content).out); };
        const std::string zero(gg::git2::hexSize(gg::git2::oidType(ctx.repo())), '0');
        input += "0 " + zero + "\t" + f.path + "\n";
        input += mode + " " + blob(gg::markers::takeBase(text)) + " 1\t" + f.path + "\n";
        input += mode + " " + blob(gg::markers::takeSide(text, 0)) + " 2\t" + f.path + "\n";
        input += mode + " " + blob(gg::markers::takeSide(text, 1)) + " 3\t" + f.path + "\n";
    }
    if (!input.empty())
        ctx.git({"update-index", "--index-info"}, input);
}

// Before switching away: expanded paths (unmerged, working tree still the committed content)
// go back to the committed blob.
void collapseConflictStages(MutationContext& ctx)
{
    std::istringstream unmerged(ctx.gitMayFail({"diff", "--name-only", "-z", "--diff-filter=U"}).out);
    for (std::string path; std::getline(unmerged, path, '\0');) {
        const auto committed = ctx.gitMayFail({"rev-parse", "-q", "--verify", "HEAD:" + path});
        const auto onDisk = ctx.gitMayFail({"hash-object", "--", path});
        if (committed.ok() && onDisk.ok() && gg::trim(committed.out) == gg::trim(onDisk.out))
            ctx.git({"reset", "-q", "--", literalPath(path)});
    }
}

// Edit commit, when no local branch contains the commit: the remote-tracking branch that does,
// with the local branch to make for it (or, when that exists behind it, to fast-forward).
struct RemoteBranch {
    std::string ref;  // refs/remotes/<remote>/<name>
    std::string name; // the branch name without the remote
    bool create = false;
};

// True when a worktree other than the open one has the branch checked out. %(worktreepath) is not used: it
// names the path of a bare repository for the branch its HEAD names, although no worktree has it.
bool checkedOutElsewhere(MutationContext& ctx, const std::string& branchRef)
{
    const char* workdir = git_repository_workdir(ctx.repo());
    for (const auto& w : gg::worktrees::parse(ctx.gitMayFail({"worktree", "list", "--porcelain", "-z"}).out))
        if (!w.bare && w.branch == branchRef && !(workdir && gg::worktrees::samePath(w.path, fs::path(workdir))))
            return true;
    return false;
}

// The first usable remote-tracking branch containing `target`; none when it is on no remote branch.
// A refusal names why the others are not usable: the local branch has diverged, another worktree has it,
// or a branch is in the way of its name (refs/heads/a and refs/heads/a/b cannot both exist).
std::optional<RemoteBranch> remoteBranchFor(MutationContext& ctx, const std::string& target, const std::string& headBranch)
{
    std::string why;
    bool any = false;
    // A remote name can hold a slash (up/stream), so the branch name is what follows the longest remote name.
    std::vector<std::string> remotes;
    for (const auto& r : gg::splitLines(ctx.gitMayFail({"remote"}).out))
        if (!r.empty())
            remotes.push_back(r);
    for (const auto& line : gg::splitLines(ctx.gitMayFail({"for-each-ref", "--contains", target,
             "--format=%(refname)\t%(symref)\t%(refname:lstrip=3)", "refs/remotes/"}).out)) {
        // Fields: ref, symref (empty unless the ref is symbolic, like refs/remotes/<remote>/HEAD), name.
        const auto tab = line.find('\t');
        const auto tab2 = tab == std::string::npos ? tab : line.find('\t', tab + 1);
        if (tab2 == std::string::npos || tab2 != tab + 1)
            continue;
        RemoteBranch candidate{line.substr(0, tab), line.substr(tab2 + 1), false};
        std::string longest;
        for (const auto& r : remotes) {
            const std::string prefix = "refs/remotes/" + r + "/";
            if (r.size() > longest.size() && candidate.ref.compare(0, prefix.size(), prefix) == 0)
                longest = r;
        }
        if (!longest.empty())
            candidate.name = candidate.ref.substr(std::string("refs/remotes/").size() + longest.size() + 1);
        if (candidate.name.empty())
            continue;
        any = true;
        const std::string local = "refs/heads/" + candidate.name;
        const std::string shown = candidate.ref.substr(std::string("refs/remotes/").size());
        if (!ctx.gitMayFail({"rev-parse", "-q", "--verify", local}).ok()) {
            // git cannot make refs/heads/<name> when a branch is below it or at a prefix of it.
            std::string inTheWay = gg::trim(ctx.gitMayFail({"for-each-ref", "--count=1", "--format=%(refname:lstrip=2)",
                                                            local + "/"}).out);
            for (auto slash = candidate.name.find('/'); inTheWay.empty() && slash != std::string::npos;
                 slash = candidate.name.find('/', slash + 1))
                if (ctx.gitMayFail({"rev-parse", "-q", "--verify", "refs/heads/" + candidate.name.substr(0, slash)}).ok())
                    inTheWay = candidate.name.substr(0, slash);
            if (!inTheWay.empty()) {
                if (why.empty())
                    why = "The commit is on " + shown + ", but the branch " + inTheWay + " is in the way of " + candidate.name;
                continue;
            }
            candidate.create = true;
            return candidate;
        }
        if (!ctx.gitMayFail({"merge-base", "--is-ancestor", local, candidate.ref}).ok()) {
            if (why.empty())
                why = "The commit is on " + shown + ", but the local branch " + candidate.name + " has diverged from it";
            continue;
        }
        if (candidate.name != headBranch && checkedOutElsewhere(ctx, local)) {
            if (why.empty())
                why = "The commit is on " + shown + ", but another worktree has the local branch " + candidate.name;
            continue;
        }
        return candidate;
    }
    if (any)
        throw MutationError{Outcome::Refused, why, {}};
    return std::nullopt;
}

} // namespace

void Actions::checkout(const std::string& target, bool detach, bool stashFirst, bool edit, const std::string& detachOther,
    const std::string& fastForwardTo)
{
    // A local branch that another worktree has: git refuses the switch. Ask to detach that worktree first.
    // A missing, prunable or bare worktree is not offered: the switch runs and git gives its error.
    if (!detach && !edit && detachOther.empty()) {
        const auto snap = m_session.snapshot();
        const auto* b = snap->findBranch(target);
        if (b && !b->isHead && !b->worktree.empty()) {
            for (const auto& w : snap->worktrees) {
                if (w.name != b->worktree || w.isCurrent || w.bare || w.missing || w.prunable || w.branch != target
                    || !fs::is_directory(w.path))
                    continue;
                const std::string otherPath = w.path.string();
                Form f;
                f.title = "Check out branch";
                f.message = target + " is checked out in worktree " + w.name + " (" + otherPath
                    + "). Detach that worktree first?";
                f.buttons.push_back({"Detach and check out", [this, target, stashFirst, otherPath, fastForwardTo](Form&) {
                                         checkout(target, false, stashFirst, false, otherPath, fastForwardTo);
                                     }});
                f.buttons.push_back({"Cancel", {}});
                m_session.app().dialogs().open(std::move(f));
                return;
            }
        }
    }
    const std::string label = edit ? "edit " + target.substr(0, 10)
        : detach                    ? "check out " + target.substr(0, 10)
                                    : "switch to " + target;
    const bool expand = m_session.app().settings().data().expandConflictStages;
    run(label,
        [target, detach, stashFirst, expand, edit, detachOther, fastForwardTo](MutationContext& ctx) {
            // Edit commit: the branch to return to is the one HEAD is on (or the current edit
            // session's) if it contains the commit, else the first local branch that does, else
            // a local branch made (or fast-forwarded) from the first remote-tracking branch that
            // does, after the switch. When there is none, HEAD detaches and no session is saved.
            // The mutation is all or nothing: a step that fails after the
            // first write runs the rollback steps, which put back the stash, HEAD and the branch.
            const std::string headBefore = gg::trim(ctx.gitMayFail({"rev-parse", "-q", "--verify", "HEAD"}).out);
            const std::string branchBefore = gg::trim(ctx.gitMayFail({"symbolic-ref", "-q", "--short", "HEAD"}).out);
            std::string branch;
            std::string head;
            std::optional<RemoteBranch> remote;
            if (edit) {
                std::vector<std::string> candidates{branchBefore};
                if (auto session = gg::edit::read(editSessionFile(ctx)))
                    candidates.push_back(session->branch);
                for (const auto& b : candidates)
                    if (!b.empty() && ctx.gitMayFail({"merge-base", "--is-ancestor", target, "refs/heads/" + b}).ok()) {
                        branch = b;
                        break;
                    }
                if (branch.empty())
                    for (const auto& b : gg::splitLines(ctx.gitMayFail(
                             {"for-each-ref", "--contains", target, "--format=%(refname:short)", "refs/heads/"}).out))
                        if (!b.empty()) {
                            branch = b;
                            break;
                        }
                if (branch.empty()) {
                    // No branch at all: the edit detaches like Check out > Detached, with no session.
                    remote = remoteBranchFor(ctx, target, candidates.front());
                    if (remote)
                        branch = remote->name;
                }
                // Read before the first write, so a target that does not resolve changes nothing.
                head = gg::trim(ctx.git({"rev-parse", "--verify", target + "^{commit}"}).out);
            }
            collapseConflictStages(ctx);
            bool stashed = false;
            if (stashFirst) {
                auto stashTip = [&ctx] { return gg::trim(ctx.gitMayFail({"rev-parse", "-q", "--verify", "refs/stash"}).out); };
                const std::string stashBefore = stashTip();
                ctx.git({"stash", "push", "-q", "-m", "ggui: before switching to " + target});
                stashed = stashTip() != stashBefore;
                if (stashed)
                    // Only on the commit it was made on; with --index, so the staged changes come back staged.
                    ctx.rollback.push_back([headBefore](MutationContext& c) {
                        const std::string safe = "your changes are in stash@{0}";
                        if (gg::trim(c.gitMayFail({"rev-parse", "-q", "--verify", "HEAD"}).out) != headBefore)
                            return safe;
                        return c.gitMayFail({"stash", "pop", "-q", "--index"}).ok() ? std::string() : safe;
                    });
            }
            // The snapshot can be old: the other worktree may have left the branch since the dialog opened.
            // Then nothing is detached and the plain switch runs (git gives its own error if the branch is used).
            std::string stays; // the text for a rollback that stops while the other worktree is detached
            if (!detachOther.empty()
                && gg::trim(ctx.gitMayFail({"-C", detachOther, "symbolic-ref", "-q", "--short", "HEAD"}).out) == target) {
                // The other worktree keeps its files, so it needs no stash. Its rollback is pushed before the
                // one for this HEAD: the rollback runs newest first, so the branch is free when it goes back.
                ctx.git({"-C", detachOther, "switch", "-q", "--detach"});
                stays = "worktree " + fs::path(detachOther).filename().string() + " stays detached";
                ctx.rollback.push_back([detachOther, target, stays](MutationContext& c) {
                    const auto res = c.gitMayFail({"-C", detachOther, "switch", "-q", target});
                    return res.ok() ? std::string() : firstLineOf(res.message()) + "; " + stays;
                });
            }
            // Pushed before the switch: a switch can fail after it moved HEAD (a post-checkout hook).
            // Nothing when HEAD did not move: git can refuse that switch too (an unmerged index, a
            // merge in progress).
            if (!branchBefore.empty() || !headBefore.empty())
                ctx.rollback.push_back([branchBefore, headBefore, stashed, stays](MutationContext& c) {
                    if (gg::trim(c.gitMayFail({"rev-parse", "-q", "--verify", "HEAD"}).out) == headBefore
                        && gg::trim(c.gitMayFail({"symbolic-ref", "-q", "--short", "HEAD"}).out) == branchBefore)
                        return std::string();
                    // The stages that expandConflictStages wrote would stop the switch.
                    collapseConflictStages(c);
                    const auto res = branchBefore.empty() ? c.gitMayFail({"switch", "-q", "--detach", headBefore})
                                                          : c.gitMayFail({"switch", "-q", branchBefore});
                    if (res.ok())
                        return std::string();
                    // This step stops the rollback, so the other worktree is not put back.
                    return firstLineOf(res.message()) + (stashed ? "; your changes are in stash@{0}" : "")
                        + (stays.empty() ? "" : "; " + stays);
                });
            if (detach)
                ctx.git({"switch", "-q", "--detach", target});
            else
                ctx.git({"switch", "-q", target});
            ctx.worktreeFollowsIndex = true;
            if (!fastForwardTo.empty() && !detach && !edit) {
                // A remote-tracking branch that is ahead: the branch just switched to moves to it. Only a
                // strictly behind branch moves; an equal, diverged or ahead one stays as it is.
                const std::string oldId = gg::trim(ctx.git({"rev-parse", "--verify", "HEAD"}).out);
                const std::string newId = gg::trim(ctx.gitMayFail({"rev-parse", "-q", "--verify", fastForwardTo + "^{commit}"}).out);
                if (!newId.empty() && newId != oldId
                    && ctx.gitMayFail({"merge-base", "--is-ancestor", oldId, newId}).ok()) {
                    ctx.git({"merge", "-q", "--ff-only", newId});
                    // --keep never overwrites a change of the working tree.
                    ctx.rollback.push_back([oldId, newId](MutationContext& c) {
                        if (gg::trim(c.gitMayFail({"rev-parse", "-q", "--verify", "HEAD"}).out) != newId)
                            return std::string();
                        const auto res = c.gitMayFail({"reset", "-q", "--keep", oldId});
                        return res.ok() ? std::string() : firstLineOf(res.message());
                    });
                }
            }
            if (remote) {
                const std::string ref = "refs/heads/" + remote->name;
                if (remote->create) {
                    // The rollback (branch -D) also removes branch.<name>.*, so it covers the upstream.
                    ctx.git({"branch", "--no-track", remote->name, remote->ref});
                    ctx.rollback.push_back([name = remote->name](MutationContext& c) {
                        const auto res = c.gitMayFail({"branch", "-D", name});
                        return res.ok() ? std::string() : firstLineOf(res.message());
                    });
                    // Not part of the edit: a configuration that cannot be written is a notice, not an error.
                    const auto up = ctx.gitMayFail({"branch", "--set-upstream-to=" + remote->ref, remote->name});
                    if (!up.ok())
                        ctx.info = "The upstream of " + remote->name + " was not set: " + firstLineOf(up.message());
                } else {
                    const std::string oldId = gg::trim(ctx.git({"rev-parse", "--verify", ref}).out);
                    ctx.git({"branch", "-f", "--no-track", remote->name, remote->ref});
                    const std::string newId = gg::trim(ctx.git({"rev-parse", "--verify", ref}).out);
                    ctx.rollback.push_back([ref, oldId, newId](MutationContext& c) {
                        const auto res = c.gitMayFail({"update-ref", ref, oldId, newId});
                        return res.ok() ? std::string() : firstLineOf(res.message());
                    });
                }
            }
            if (expand)
                expandConflictStages(ctx);
            if (edit && branch.empty()) {
                // No local branch to return to: an old session must not show a wrong commit.
                gg::edit::clear(editSessionFile(ctx));
            } else if (edit) {
                // Counted after the branch step: the local branch made or moved from the
                // remote-tracking branch is one of the branches that the edit restacks.
                // (At least 0: a walk that stops on an error gives a short list.)
                const int n = std::max(0, static_cast<int>(gg::rewrite::descendants(ctx.repo(), {head}).size()) - 1);
                if (!gg::edit::write(editSessionFile(ctx), {head, branch, n}))
                    throw MutationError{Outcome::Failed, "The edit session file was not written", {}};
            }
            ctx.submodules = SubmoduleSync::Update;
        },
        [this, label, target, detach, edit, detachOther, fastForwardTo](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::Ok && !e.message.empty()) {
                m_session.app().notify(App::Notice::Warning, label, e.message);
                return;
            }
            if (e.outcome == Outcome::LocalChanges) {
                Form f;
                f.title = "Stash and switch";
                f.message = "Your local changes would be overwritten by the checkout.\n\n" + e.message
                    + "\n\nStash them first and then switch?";
                f.buttons.push_back(
                    {"Stash and switch",
                     [this, target, detach, edit, detachOther, fastForwardTo](Form&) {
                         checkout(target, detach, true, edit, detachOther, fastForwardTo);
                     }});
                f.buttons.push_back({"Cancel", {}});
                m_session.app().dialogs().open(std::move(f));
                return;
            }
            handleDefault(e);
        });
}

void Actions::editCommit(const core::Oid& id)
{
    checkout(id.hex(), true, false, true);
}

// ---- branches, tags, remotes -----------------------------------------------------------------------

void Actions::createBranch(const std::string& name, const std::string& at, bool checkoutAfter)
{
    run("create branch " + name, [name, at, checkoutAfter](MutationContext& ctx) {
        if (checkoutAfter) {
            ctx.git({"switch", "-q", "-c", name, "--end-of-options", at});
            ctx.worktreeFollowsIndex = true;
            ctx.submodules = SubmoduleSync::Update;
        } else {
            ctx.git({"branch", "--", name, at});
        }
    });
}

void Actions::renameBranch(const std::string& from, const std::string& to)
{
    run("rename branch " + from, [from, to](MutationContext& ctx) { ctx.git({"branch", "-m", "--", from, to}); });
}

void Actions::deleteBranch(const std::string& name, bool force, const std::vector<std::string>& remotes, bool local)
{
    deleteBranches({BranchDelete{name, force, remotes, local}});
}

void Actions::deleteBranches(std::vector<BranchDelete> items)
{
    if (items.empty())
        return;
    bool network = false;
    bool anyLocal = false;
    for (const auto& item : items) {
        network = network || !item.remotes.empty();
        anyLocal = anyLocal || item.local;
    }
    const std::string verb = anyLocal ? (network ? "forget local and delete remote" : "forget local") : "delete remote";
    const std::string label = items.size() == 1 ? verb + " branch " + items[0].name : verb + " " + std::to_string(items.size()) + " branches";
    run(label,
        [items = std::move(items)](MutationContext& ctx) {
            for (const auto& item : items) {
                for (const auto& r : item.remotes) {
                    ctx.git({"push", "--progress", r, "--delete", item.name}, {}, true);
                    // The remote branch is gone: a local branch that tracked it tracks nothing now. (%(upstream)
                    // comes from the config, so it names the deleted ref still.) The branch that this operation
                    // deletes too is left alone.
                    const std::string gone = "refs/remotes/" + r + "/" + item.name;
                    const auto heads = ctx.gitMayFail({"for-each-ref", "--format=%(refname:lstrip=2)%00%(upstream)", "refs/heads"});
                    for (size_t from = 0; from < heads.out.size();) {
                        size_t end = heads.out.find('\n', from);
                        if (end == std::string::npos)
                            end = heads.out.size();
                        const std::string line = heads.out.substr(from, end - from);
                        from = end + 1;
                        const size_t nul = line.find('\0');
                        if (nul == std::string::npos || line.compare(nul + 1, std::string::npos, gone) != 0)
                            continue;
                        const std::string tracker = line.substr(0, nul);
                        if (!(item.local && tracker == item.name))
                            ctx.git({"branch", "--unset-upstream", tracker});
                    }
                }
                if (item.local)
                    ctx.git({"branch", item.force ? "-D" : "-d", item.name});
            }
        },
        {}, network);
}

void Actions::moveBranch(const std::string& name, const std::string& to)
{
    run("move branch " + name, [name, to](MutationContext& ctx) {
        // Read HEAD now: the snapshot can be stale.
        const bool current = gg::trim(ctx.gitMayFail({"symbolic-ref", "-q", "HEAD"}).out) == "refs/heads/" + name;
        if (current) {
            // The checked-out branch: keep local changes, refuse when they conflict.
            const std::string id = gg::trim(ctx.git({"rev-parse", "--verify", "--end-of-options", to + "^{commit}"}).out);
            ctx.git({"reset", "-q", "--keep", id});
            ctx.worktreeFollowsIndex = true;
            ctx.submodules = SubmoduleSync::Update;
        } else {
            const std::string id = gg::trim(ctx.git({"rev-parse", "--verify", "--end-of-options", to + "^{commit}"}).out);
            ctx.git({"update-ref", "-m", "ggui: move branch", "refs/heads/" + name, id});
        }
    });
}

void Actions::moveTag(const std::string& name, const std::string& to)
{
    run("move tag " + name, [name, to](MutationContext& ctx) {
        const std::string id = gg::trim(ctx.git({"rev-parse", "--verify", "--end-of-options", to + "^{commit}"}).out);
        const std::string ref = "refs/tags/" + name;
        if (gg::trim(ctx.git({"cat-file", "-t", ref}).out) == "tag") {
            // An annotated tag stays annotated: a new tag object with the old message (the tagger is you, now).
            const std::string message = ctx.git({"for-each-ref", "--format=%(contents)", ref}).out;
            for (const char* mark : {"-----BEGIN PGP SIGNATURE-----", "-----BEGIN SSH SIGNATURE-----", "-----BEGIN SIGNED MESSAGE-----"})
                if (message.find(mark) != std::string::npos)
                    throw MutationError{Outcome::Refused, "A signed tag cannot move: the signature would break.", {}};
            ctx.git({"-c", "tag.gpgSign=false", "tag", "-f", "-a", "--cleanup=verbatim", "-F", "-", "--", name, id}, message);
        } else
            ctx.git({"update-ref", "-m", "ggui: move tag", ref, id});
    });
}

void Actions::resetBranch(const std::string& branch, const core::Oid& commit, ResetMode mode, bool confirmed)
{
    const char* word = mode == ResetMode::Soft ? "soft" : mode == ResetMode::Mixed ? "mixed" : "hard";
    const std::string id = commit.hex();
    const bool check = mode == ResetMode::Hard && !confirmed;
    run("reset " + branch + " to " + m_session.shortId(commit) + " (" + word + ")",
        [id, word, mode, branch, check](MutationContext& ctx) {
            // The dialog was open while HEAD could move (a terminal): the reset acts on HEAD, so check it now.
            if (gg::trim(ctx.gitMayFail({"symbolic-ref", "-q", "HEAD"}).out) != "refs/heads/" + branch)
                throw MutationError{Outcome::Refused, "HEAD is not on " + branch + " any more.", {}};
            if (check) {
                // What a hard reset deletes: changes of tracked files, and an untracked file (or a directory
                // with one) that the commit has too. Read now, not from the cached status. Ignored files stay
                // out: git treats them as expendable (as `checkout` does).
                std::vector<std::string> tracked, clash;
                std::vector<std::string> untracked;
                const auto st = ctx.git({"--no-optional-locks", "status", "--porcelain=v1", "-z", "--ignore-submodules=none", "--untracked-files=all"});
                size_t pos = 0;
                while (pos < st.out.size()) {
                    size_t end = st.out.find('\0', pos);
                    if (end == std::string::npos)
                        end = st.out.size();
                    const std::string entry = st.out.substr(pos, end - pos);
                    pos = end + 1;
                    if (entry.size() < 4)
                        continue;
                    const std::string path = entry.substr(3);
                    if (entry[0] == '?')
                        untracked.push_back(path);
                    else
                        tracked.push_back(path);
                    if (entry[0] == 'R' || entry[0] == 'C' || entry[1] == 'R' || entry[1] == 'C') {
                        const size_t old = st.out.find('\0', pos); // a rename or copy: the old path follows
                        pos = old == std::string::npos ? st.out.size() : old + 1;
                    }
                }
                if (!untracked.empty()) {
                    // Paths of the commit, and the directories above them.
                    std::set<std::string> files, dirs;
                    // NUL-separated: git quotes a path with a non-ASCII byte otherwise (status gives it raw).
                    const std::string tree = ctx.git({"ls-tree", "-r", "-z", "--name-only", id}).out;
                    for (size_t from = 0; from < tree.size();) {
                        size_t end = tree.find('\0', from);
                        if (end == std::string::npos)
                            end = tree.size();
                        const std::string f = tree.substr(from, end - from);
                        from = end + 1;
                        if (f.empty())
                            continue;
                        files.insert(f);
                        for (size_t slash = f.find('/'); slash != std::string::npos; slash = f.find('/', slash + 1))
                            dirs.insert(f.substr(0, slash));
                    }
                    for (const auto& listed : untracked) {
                        // An untracked nested repository is listed as "dir/".
                        const std::string u = !listed.empty() && listed.back() == '/' ? listed.substr(0, listed.size() - 1) : listed;
                        bool hit = files.count(u) > 0 || dirs.count(u) > 0;
                        for (size_t slash = u.find('/'); !hit && slash != std::string::npos; slash = u.find('/', slash + 1))
                            hit = files.count(u.substr(0, slash)) > 0;
                        if (hit)
                            clash.push_back(listed);
                    }
                }
                if (!tracked.empty() || !clash.empty()) {
                    auto list = [](const std::vector<std::string>& v) {
                        std::string out;
                        for (size_t i = 0; i < v.size() && i < 5; ++i)
                            out += "\n  " + v[i];
                        if (v.size() > 5)
                            out += "\n  and " + std::to_string(v.size() - 5) + " more";
                        return out;
                    };
                    std::string why;
                    if (!tracked.empty())
                        why += "Changes of tracked files:" + list(tracked);
                    if (!clash.empty())
                        why += std::string(why.empty() ? "" : "\n\n") + "Untracked files that the commit also has:" + list(clash);
                    throw MutationError{Outcome::LocalChanges, why, {}};
                }
            }
            ctx.git({"reset", "-q", std::string("--") + word, id});
            // Only a hard reset changes the working tree along with the index.
            ctx.worktreeFollowsIndex = mode == ResetMode::Hard;
            // A hard reset also discards the changes in the submodule working trees.
            if (mode == ResetMode::Hard)
                ctx.submodules = SubmoduleSync::ForceUpdate;
        },
        [this, branch, commit, mode](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::LocalChanges) {
                Form f;
                f.title = "Discard changes";
                f.message = "The hard reset discards these. Changes of tracked files and untracked files cannot be "
                            "recovered.\n\n" + e.message;
                f.buttons.push_back({"Reset hard", [this, branch, commit, mode](Form&) { resetBranch(branch, commit, mode, true); }});
                f.buttons.back().danger = true;
                f.buttons.push_back({"Cancel", {}});
                m_session.app().dialogs().open(std::move(f));
                return;
            }
            handleDefault(e);
        });
}

void Actions::setUpstream(const std::string& branch, const std::string& upstream)
{
    run("set upstream of " + branch,
        [branch, upstream](MutationContext& ctx) { ctx.git({"branch", "--set-upstream-to=" + upstream, branch}); });
}

void Actions::unsetUpstream(const std::string& branch)
{
    run("unset upstream of " + branch, [branch](MutationContext& ctx) { ctx.git({"branch", "--unset-upstream", branch}); });
}

void Actions::fastForward(const std::string& branch)
{
    run("fast-forward " + branch, [branch](MutationContext& ctx) {
        // Read HEAD now: the snapshot can be stale.
        const bool current = gg::trim(ctx.gitMayFail({"symbolic-ref", "-q", "HEAD"}).out) == "refs/heads/" + branch;
        if (current) {
            ctx.git({"merge", "-q", "--ff-only", "@{upstream}"});
            ctx.worktreeFollowsIndex = true;
            ctx.submodules = SubmoduleSync::Update;
        } else {
            const std::string up = gg::trim(ctx.git({"rev-parse", "--symbolic-full-name", branch + "@{upstream}"}).out);
            ctx.git({"fetch", "-q", ".", up + ":refs/heads/" + branch});
        }
    });
}

void Actions::createTag(const std::string& name, const std::string& at, const std::string& message)
{
    run("create tag " + name, [name, at, message](MutationContext& ctx) {
        if (message.empty())
            ctx.git({"tag", "--", name, at});
        else
            ctx.git({"tag", "-a", "-F", "-", "--", name, at}, message);
    });
}

void Actions::deleteTags(std::vector<std::string> names)
{
    if (names.empty())
        return;
    const std::string label = names.size() == 1 ? "forget local tag " + names[0] : "forget local " + std::to_string(names.size()) + " tags";
    run(label, [names = std::move(names)](MutationContext& ctx) {
        // One update-ref call with the names on stdin: a command line with many tags is too long.
        ctx.git({"update-ref", "--stdin"}, deleteCommands(names, "refs/tags/"));
    });
}

// Never push first-class conflicts (§4.10 Safety, P1): refuse before git runs.
static void refuseConflicted(MutationContext& ctx, const std::string& local, const std::string& remoteOid,
    const std::string& hideRemote)
{
    const auto conflicted = gg::outgoing::conflictedOutgoing(ctx.cwd(), local, hideRemote, remoteOid);
    if (conflicted.empty())
        return;
    std::string list;
    for (const auto& c : conflicted) {
        list += c.id + " " + c.subject + "\n";
        for (const auto& f : c.files)
            list += "    " + f + "\n";
    }
    throw MutationError{Outcome::Refused, "The pushed commits contain first-class conflicts", list};
}

void Actions::pushTag(const std::string& remote, const std::string& tag)
{
    run("push tag " + tag,
        [remote, tag](MutationContext& ctx) {
            // (A tag of a tree or a blob holds no commit.)
            const auto oid = ctx.gitMayFail({"rev-parse", "--verify", "-q", "refs/tags/" + tag + "^{commit}"});
            if (oid.ok())
                refuseConflicted(ctx, gg::trim(oid.out), {}, remote);
            std::vector<std::string> args{"push", "--progress"};
            const std::string recurse = pushRecurseOption(ctx);
            if (!recurse.empty())
                args.push_back(recurse);
            args.push_back(remote);
            args.push_back("refs/tags/" + tag);
            ctx.git(args, {}, true);
        },
        [this](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::Refused)
                m_session.app().dialogs().pushRefused(m_session, e.message, e.detail);
            else
                handleDefault(e);
        },
        true);
}

void Actions::deleteRemoteTags(const std::string& remote, std::vector<std::string> tags)
{
    if (tags.empty())
        return;
    const std::string label = tags.size() == 1 ? "delete remote tag " + tags[0] + " on " + remote
                                               : "delete remote " + std::to_string(tags.size()) + " tags on " + remote;
    run(label,
        [remote, tags = std::move(tags)](MutationContext& ctx) {
            std::vector<std::string> args{"push", "--progress", remote, "--delete"};
            for (const auto& t : tags)
                args.push_back("refs/tags/" + t);
            ctx.git(args, {}, true);
        },
        {}, true);
}

void Actions::addRemote(const std::string& name, const std::string& url)
{
    run("add remote " + name, [name, url](MutationContext& ctx) { ctx.git({"remote", "add", "--", name, url}); });
}

void Actions::removeRemote(const std::string& name)
{
    run("remove remote " + name, [name](MutationContext& ctx) { ctx.git({"remote", "remove", name}); });
}

void Actions::setRemoteUrl(const std::string& name, const std::string& url)
{
    run("set URL of " + name, [name, url](MutationContext& ctx) { ctx.git({"remote", "set-url", "--", name, url}); }, {}, false,
        false);
}

void Actions::setPruneOnFetch(const std::string& name, bool prune)
{
    run("prune on fetch for " + name,
        [name, prune](MutationContext& ctx) {
            ctx.git({"config", "--local", "remote." + name + ".prune", prune ? "true" : "false"});
        },
        {}, false, false);
}

// ---- network ---------------------------------------------------------------------------------------

namespace {

// One `remote.<r>.fetch` refspec as a mapping from remote ref names to local ones.
struct FetchMap {
    std::string srcPrefix, srcSuffix, dstPrefix, dstSuffix;
    bool wildcard = false;
};

std::optional<FetchMap> parseFetchRefspec(std::string spec)
{
    if (!spec.empty() && spec[0] == '+')
        spec.erase(0, 1);
    const auto colon = spec.find(':');
    if (spec.empty() || spec[0] == '^' || colon == std::string::npos)
        return std::nullopt;
    const std::string src = spec.substr(0, colon);
    const std::string dst = spec.substr(colon + 1);
    const auto sStar = src.find('*');
    const auto dStar = dst.find('*');
    if ((sStar == std::string::npos) != (dStar == std::string::npos))
        return std::nullopt;
    FetchMap m;
    if (sStar == std::string::npos) {
        m.srcPrefix = src;
        m.dstPrefix = dst;
        return m;
    }
    m.wildcard = true;
    m.srcPrefix = src.substr(0, sStar);
    m.srcSuffix = src.substr(sStar + 1);
    m.dstPrefix = dst.substr(0, dStar);
    m.dstSuffix = dst.substr(dStar + 1);
    return m;
}

// The remote ref that the refspec maps to the local ref `dst`, if it does.
std::optional<std::string> fetchSource(const FetchMap& m, const std::string& dst)
{
    if (!m.wildcard)
        return dst == m.dstPrefix ? std::optional<std::string>(m.srcPrefix) : std::nullopt;
    if (dst.size() < m.dstPrefix.size() + m.dstSuffix.size() || dst.compare(0, m.dstPrefix.size(), m.dstPrefix) != 0
        || dst.compare(dst.size() - m.dstSuffix.size(), m.dstSuffix.size(), m.dstSuffix) != 0)
        return std::nullopt;
    const std::string mid = dst.substr(m.dstPrefix.size(), dst.size() - m.dstPrefix.size() - m.dstSuffix.size());
    return m.srcPrefix + mid + m.srcSuffix;
}

} // namespace

void Actions::fetch(const std::string& remote, bool prune, bool tags)
{
    const std::string label = remote.empty() ? "fetch all remotes" : "fetch " + remote;
    std::vector<std::string> remotes;
    std::vector<std::string> allRemotes;
    for (const auto& r : m_session.snapshot()->remotes)
        allRemotes.push_back(r.name);
    if (!remote.empty())
        remotes.push_back(remote);
    else
        remotes = allRemotes;
    run(label,
        [remotes, allRemotes, prune, tags](MutationContext& ctx) {
            // One remote after the other: a failure is collected and the next remote still runs.
            auto fetchOne = [&](const std::string& r) {
                // Prune: the parameter, else remote.<r>.prune, else fetch.prune (git config, may be unset).
                bool pruneNow = prune;
                if (!pruneNow) {
                    for (const std::string& key : std::vector<std::string>{"remote." + r + ".prune", "fetch.prune"}) {
                        const gg::RunResult res = ctx.gitMayFail({"config", "--type=bool", "--get", key});
                        if (res.ok()) {
                            pruneNow = gg::trim(res.out) == "true";
                            break;
                        }
                    }
                }
                // The configured refspecs. Only a refs/heads/<name> source that maps to refs/remotes/<r>/<name>
                // gives a tracked branch. A name that another refspec maps from elsewhere is not one.
                std::vector<FetchMap> maps;
                for (const auto& line : gg::splitLines(ctx.gitMayFail({"config", "--get-all", "remote." + r + ".fetch"}).out))
                    if (auto m = parseFetchRefspec(gg::trim(line)))
                        maps.push_back(*m);
                if (maps.empty())
                    maps.push_back(*parseFetchRefspec("+refs/heads/*:refs/remotes/" + r + "/*"));
                const std::string headsRef = "refs/heads/";
                auto isBranch = [&](const std::string& name) {
                    const std::string dst = "refs/remotes/" + r + "/" + name;
                    bool fromHeads = false;
                    for (const auto& m : maps) {
                        const auto src = fetchSource(m, dst);
                        if (!src)
                            continue;
                        if (*src != headsRef + name)
                            return false; // a source outside refs/heads (or another name) owns the ref
                        fromHeads = true;
                    }
                    if (!fromHeads)
                        return false;
                    // A remote named "<r>/<x>" owns refs/remotes/<r>/<x>/*.
                    for (const auto& o : allRemotes)
                        if (o.size() > r.size() + 1 && o.compare(0, r.size() + 1, r + "/") == 0
                            && name.compare(0, o.size() - r.size(), o.substr(r.size() + 1) + "/") == 0)
                            return false;
                    return true;
                };
                // The remote-tracking branches that exist here. Fetch updates only these.
                const std::string trackedPrefix = "refs/remotes/" + r + "/";
                std::vector<std::string> tracked;
                std::map<std::string, std::string> oldOid; // the oid of each tracked branch before the fetch
                for (const auto& line : gg::splitLines(ctx.git({"for-each-ref", "--format=%(refname) %(objectname)", trackedPrefix}).out)) {
                    const auto sp = line.rfind(' ');
                    if (sp == std::string::npos || line.compare(0, trackedPrefix.size(), trackedPrefix) != 0)
                        continue;
                    const std::string name = line.substr(trackedPrefix.size(), sp - trackedPrefix.size());
                    if (!name.empty() && name != "HEAD" && isBranch(name)) {
                        tracked.push_back(name);
                        oldOid[name] = line.substr(sp + 1);
                    }
                }
                const std::string notracked = "No tracked branches on " + r + ". Use Fetch more.";
                bool warned = false;
                auto warn = [&] {
                    if (warned)
                        return;
                    warned = true;
                    ctx.warning = ctx.warning.empty() ? notracked : ctx.warning + "\n" + notracked;
                };
                if (tracked.empty() && !tags) {
                    warn();
                    return;
                }
                // The branches on the remote. A failure here fails the mutation, as a failed fetch does.
                const auto headNames = gg::lsRemoteNames(ctx.git({"ls-remote", "--heads", "--refs", r}).out, "refs/heads/");
                const std::set<std::string> heads(headNames.begin(), headNames.end());
                // An empty list while branches are tracked may be a hidden or broken answer: do not prune on it.
                if (heads.empty() && !tracked.empty()) {
                    pruneNow = false;
                    const std::string msg = r + ": the remote lists no branches, so nothing is pruned";
                    ctx.warning = ctx.warning.empty() ? msg : ctx.warning + "\n" + msg;
                }
                std::vector<std::string> live;
                std::vector<std::string> stale;
                for (const auto& b : tracked)
                    (heads.count(b) ? live : stale).push_back(b);
                std::string refspecs;
                for (const auto& b : live)
                    refspecs += "+refs/heads/" + b + ":" + trackedPrefix + b + "\n";
                // With no branch to fetch, a tags refspec stops git from using the configured refspecs.
                // Explicit tag refspecs would also let --prune delete local tags: use --tags when possible.
                const bool tagsRefspec = tags && live.empty();
                if (tagsRefspec)
                    refspecs += "refs/tags/*:refs/tags/*\n";
                if (!refspecs.empty()) {
                    std::vector<std::string> args{"fetch", "--progress"};
                    if (tags && !tagsRefspec)
                        args.emplace_back("--tags");
                    else if (!tags)
                        args.emplace_back("--no-tags");
                    // A tags refspec must not prune: git would delete the local tags that the remote lacks,
                    // also when the git config asks for prune.
                    if (tagsRefspec)
                        args.emplace_back("--no-prune");
                    else if (pruneNow)
                        args.emplace_back("--prune");
                    args.emplace_back("--stdin");
                    args.push_back(r);
                    ctx.git(args, refspecs, true);
                }
                if (pruneNow)
                    for (const auto& b : stale)
                        ctx.gitMayFail({"update-ref", "-d", trackedPrefix + b, oldOid[b]}); // a moved ref fails here: keep it
                if (live.empty() && !tracked.empty() && !tags)
                    warn();
            };
            std::vector<std::pair<std::string, MutationError>> failures;
            for (const auto& r : remotes) {
                try {
                    fetchOne(r);
                } catch (const MutationError& e) {
                    if (e.outcome == core::Outcome::Cancelled)
                        throw;
                    failures.emplace_back(r, e);
                }
            }
            if (failures.size() == 1)
                throw failures.front().second; // keeps the failure class and the original text
            if (failures.empty())
                return;
            MutationError all{Outcome::Failed, {}, {}};
            for (const auto& [r, e] : failures) {
                all.message += (all.message.empty() ? "" : "\n") + r + ": " + e.message;
                all.detail += (all.detail.empty() ? "" : "\n") + r + ": " + (e.detail.empty() ? e.message : e.detail);
            }
            throw all;
        },
        {}, true);
}

void Actions::fetchRefs(const std::string& remote, std::vector<std::string> branches, std::vector<std::string> tags)
{
    if (branches.empty() && tags.empty())
        return;
    run("fetch more from " + remote,
        [remote, branches = std::move(branches), tags = std::move(tags)](MutationContext& ctx) {
            std::string refspecs;
            for (const auto& b : branches)
                refspecs += "+refs/heads/" + b + ":refs/remotes/" + remote + "/" + b + "\n";
            for (const auto& t : tags)
                refspecs += "refs/tags/" + t + ":refs/tags/" + t + "\n";
            ctx.git({"fetch", "--progress", "--no-tags", "--no-prune", "--stdin", remote}, refspecs, true);
        },
        {}, true);
}

void Actions::forgetRefs(const std::string& remote, std::vector<std::string> branches, std::vector<std::string> tags)
{
    std::vector<std::string> refs;
    for (const auto& b : branches)
        refs.push_back("refs/remotes/" + remote + "/" + b);
    for (const auto& t : tags)
        refs.push_back("refs/tags/" + t);
    forgetRefsAs("forget local refs of " + remote, std::move(refs));
}

void Actions::forgetRefs(std::vector<std::string> fullRefs)
{
    const std::string label = "forget local " + std::to_string(fullRefs.size()) + " refs";
    forgetRefsAs(label, std::move(fullRefs));
}

void Actions::forgetRefsAs(const std::string& label, std::vector<std::string> fullRefs)
{
    if (fullRefs.empty())
        return;
    run(label, [fullRefs = std::move(fullRefs)](MutationContext& ctx) {
        // One call for all refs. A ref that is already gone is no error.
        ctx.git({"update-ref", "--stdin"}, deleteCommands(fullRefs, ""));
    });
}

// Refuses when a populated submodule has commits that no branch or remote has: an update would orphan them.
// An uninitialized submodule has no commits to lose.
static void refuseOrphanedCommits(MutationContext& ctx, const std::string& path)
{
    if (!fs::exists(ctx.cwd() / path / ".git"))
        return;
    const auto r = ctx.gitMayFail({"-C", path, "rev-list", "HEAD", "--not", "--branches", "--remotes", "-1"});
    if (!r.ok())
        throw MutationError{Outcome::Refused, "The commits of the submodule " + path + " cannot be checked: " + firstLineOf(r.message()), {}};
    if (!gg::trim(r.out).empty())
        throw MutationError{Outcome::Refused,
            "The submodule " + path + " has commits on a detached HEAD that no branch has. An update would orphan them: create a branch for them first.",
            {}};
}

void Actions::submoduleInit(const std::string& path)
{
    run("initialize submodule " + path,
        [path](MutationContext& ctx) { ctx.git({"submodule", "update", "--init", "--recursive", "--progress", "--", literalPath(path)}, {}, true); },
        {}, true);
}

void Actions::submoduleUpdate(const std::string& path)
{
    run("update submodule " + path,
        [path](MutationContext& ctx) {
            refuseOrphanedCommits(ctx, path);
            ctx.git({"submodule", "update", "--recursive", "--progress", "--", literalPath(path)}, {}, true);
        },
        {}, true);
}

void Actions::submoduleUpdateRemote(const std::string& path)
{
    run("update submodule " + path + " to remote branch",
        [path](MutationContext& ctx) {
            refuseOrphanedCommits(ctx, path);
            ctx.git({"submodule", "update", "--remote", "--recursive", "--progress", "--", literalPath(path)}, {}, true);
        },
        {}, true);
}

void Actions::submoduleSyncUrl(const std::string& path)
{
    run("sync URL of submodule " + path,
        [path](MutationContext& ctx) {
            ctx.git({"submodule", "sync", "--recursive", "--", literalPath(path)});
            ctx.git({"submodule", "update", "--init", "--recursive", "--progress", "--", literalPath(path)}, {}, true);
        },
        {}, true);
}

// The name of the submodule at `path` in .gitmodules (it is the path by default, but may differ). With -z
// an entry is "key\nvalue\0", so a name with spaces or other special characters stays whole.
static std::string submoduleNameOf(MutationContext& ctx, const std::string& path)
{
    const auto r = ctx.gitMayFail({"config", "-z", "-f", ".gitmodules", "--get-regexp", R"(^submodule\..*\.path$)"});
    if (!r.ok())
        return path;
    const std::string head = "submodule.", tail = ".path";
    size_t pos = 0;
    while (pos < r.out.size()) {
        size_t end = r.out.find('\0', pos);
        if (end == std::string::npos)
            end = r.out.size();
        const std::string entry = r.out.substr(pos, end - pos);
        pos = end + 1;
        const auto nl = entry.find('\n');
        if (nl == std::string::npos || entry.compare(0, head.size(), head) != 0)
            continue;
        const std::string key = entry.substr(0, nl);
        if (key.size() <= head.size() + tail.size() || entry.substr(nl + 1) != path)
            continue;
        return key.substr(head.size(), key.size() - head.size() - tail.size());
    }
    return path;
}

// Whether a submodule name is safe as a folder below .git/modules: no empty part, "." or "..".
static bool submoduleNameSafe(const std::string& name)
{
    std::string part;
    for (size_t i = 0; i <= name.size(); ++i) {
        if (i < name.size() && name[i] != '/' && name[i] != '\\') {
            part += name[i];
            continue;
        }
        if (part.empty() || part == "." || part == "..")
            return false;
        part.clear();
    }
    return true;
}

// Whether `data` is below `modules`, not `modules` itself (symbolic links and ".." resolved).
static bool strictChildOf(const fs::path& data, const fs::path& modules)
{
    std::error_code ec1, ec2;
    const fs::path d = fs::weakly_canonical(data, ec1);
    const fs::path m = fs::weakly_canonical(modules, ec2);
    if (ec1 || ec2)
        return false;
    const fs::path rel = d.lexically_relative(m);
    return !rel.empty() && rel != "." && *rel.begin() != "..";
}

// Deletes a directory tree. Git makes its object files read-only and Windows refuses to delete those.
static void removeTree(const fs::path& dir, std::error_code& ec)
{
    std::error_code ignored;
    for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ignored), end;
         !ignored && it != end; it.increment(ignored))
        fs::permissions(it->path(), fs::perms::owner_write, fs::perm_options::add | fs::perm_options::nofollow, ignored);
    gg::removeTree(dir, ec);
}

void Actions::submoduleRemove(const std::string& path, bool deleteData)
{
    run("remove submodule " + path,
        [path, deleteData](MutationContext& ctx) {
            const std::string name = submoduleNameOf(ctx, path);
            if (!submoduleNameSafe(name))
                throw MutationError{Outcome::Refused, "The name of the submodule is not valid: \"" + name + "\"", {}};
            auto gitPath = [&ctx](const std::string& what) {
                const fs::path rel = gg::trim(ctx.git({"rev-parse", "--git-path", what}).out);
                return rel.is_absolute() ? rel : ctx.cwd() / rel;
            };
            const fs::path data = gitPath("modules/" + name);
            // Nothing changes before this check: the data folder must be a strict child of .git/modules.
            if (!strictChildOf(data, gitPath("modules")))
                throw MutationError{Outcome::Refused, "The repository data of the submodule is not below .git/modules: " + data.string(), {}};
            // deinit -f discards the working tree: refuse when it has changes, untracked files or a stash.
            if (fs::exists(ctx.cwd() / path / ".git")) {
                const auto st = ctx.gitMayFail({"-C", path, "status", "--porcelain", "--untracked-files=all"});
                const auto sl = ctx.gitMayFail({"-C", path, "stash", "list"});
                if (!st.ok() || !sl.ok())
                    throw MutationError{Outcome::Refused, "The submodule " + path + " cannot be checked: " + firstLineOf((st.ok() ? sl : st).message()), {}};
                if (!gg::trim(st.out).empty() || !gg::trim(sl.out).empty())
                    throw MutationError{Outcome::Refused,
                        "The submodule " + path + " has changes, untracked files or a stash. Commit, discard or stash them in the submodule first.",
                        {}};
            }
            const bool hasData = deleteData && fs::is_directory(data);
            if (hasData) {
                // The commits that no remote has: on a branch, on HEAD (a detached one) or in the stash.
                const bool populated = fs::exists(ctx.cwd() / path / ".git");
                const std::vector<std::string> where = populated ? std::vector<std::string>{"-C", path}
                                                                 : std::vector<std::string>{"--git-dir=" + data.string()};
                auto inRepo = [&where](std::vector<std::string> args) {
                    args.insert(args.begin(), where.begin(), where.end());
                    return args;
                };
                std::vector<std::string> log{"log", "--branches"};
                for (const char* ref : {"HEAD", "refs/stash"})
                    if (ctx.gitMayFail(inRepo({"rev-parse", "--verify", "-q", ref})).ok())
                        log.emplace_back(ref);
                log.insert(log.end(), {"--not", "--remotes", "-1", "--format=%H"});
                const auto r = ctx.gitMayFail(inRepo(std::move(log)));
                if (!r.ok())
                    throw MutationError{Outcome::Refused, "The commits of the submodule cannot be checked: " + firstLineOf(r.message()), {}};
                if (!gg::trim(r.out).empty())
                    throw MutationError{Outcome::Refused,
                        "The submodule " + path + " has commits that are not on a remote. Its repository data is kept: push them or clear the option to delete the data.",
                        {}};
            }
            ctx.git({"submodule", "deinit", "-f", "--", literalPath(path)});
            ctx.git({"rm", "-f", "-q", "--", literalPath(path)});
            if (!hasData)
                return;
            // The git commands above ran since the first check: a link may have replaced the folder. Check again.
            if (!strictChildOf(data, gitPath("modules"))) {
                ctx.warning = "The repository data " + data.string() + " is not below .git/modules now. It was not deleted.";
                return;
            }
            std::error_code ec;
            removeTree(data, ec);
            if (ec)
                ctx.warning = "The repository data " + data.string() + " was not deleted: " + ec.message();
        },
        {}, false);
}

std::string Actions::submodulePathProblem(const std::string& path)
{
    const std::string p = gg::trim(path);
    if (p.empty())
        return "The path is empty";
    if (p.front() == '/' || p.front() == '\\' || fs::path(p).is_absolute() || fs::path(p).has_root_name())
        return "The path must be relative to the working directory";
    std::string part;
    for (size_t i = 0; i <= p.size(); ++i) {
        if (i < p.size() && p[i] != '/' && p[i] != '\\') {
            part += p[i];
            continue;
        }
        if (part == "..")
            return "The path must not contain \"..\"";
        part.clear();
    }
    return {};
}

std::string Actions::submoduleUrlProblem(const std::string& url)
{
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos)
        return {};
    const size_t end = url.find_first_of("/?#", scheme + 3);
    const std::string authority = url.substr(scheme + 3, end == std::string::npos ? end : end - scheme - 3);
    const size_t at = authority.rfind('@');
    if (at == std::string::npos)
        return {};
    std::string user = authority.substr(0, at);
    // A percent-encoded colon is a colon for git.
    for (size_t i; (i = std::min(user.find("%3A"), user.find("%3a"))) != std::string::npos;)
        user.replace(i, 3, ":");
    const size_t colon = user.find(':');
    if (colon == std::string::npos || colon + 1 == user.size())
        return {};
    return "The URL contains a password. Remove it and use a credential helper.";
}

void Actions::submoduleAdd(const std::string& url, const std::string& path, const std::string& branch)
{
    run("add submodule " + path,
        [url = gg::trim(url), path = gg::trim(path), branch](MutationContext& ctx) {
            if (url.empty())
                throw MutationError{Outcome::Refused, "The URL is empty", {}};
            if (const std::string problem = submoduleUrlProblem(url); !problem.empty())
                throw MutationError{Outcome::Refused, problem, {}};
            if (const std::string problem = submodulePathProblem(path); !problem.empty())
                throw MutationError{Outcome::Refused, problem, {}};
            std::vector<std::string> args{"submodule", "add", "--progress"};
            if (!branch.empty()) {
                args.emplace_back("-b");
                args.push_back(branch);
            }
            args.insert(args.end(), {"--", url, path});
            ctx.git(std::move(args), {}, true);
        },
        {}, true);
}

void Actions::pull(PullMode mode, bool autostash)
{
    run("pull",
        [mode, autostash](MutationContext& ctx) {
            std::vector<std::string> args{"pull", "--progress"};
            if (mode == PullMode::Merge)
                args.emplace_back("--no-rebase");
            else if (mode == PullMode::Rebase)
                args.emplace_back("--rebase");
            else if (mode == PullMode::FastForwardOnly)
                args.emplace_back("--ff-only");
            if (autostash)
                args.emplace_back("--autostash");
            // A pull without a refspec uses the default refspec of the remote. That brings back the
            // remote-tracking branches that the user forgot. Name the upstream branch to avoid this.
            const auto head = ctx.gitMayFail({"symbolic-ref", "-q", "--short", "HEAD"});
            if (head.ok()) {
                const std::string branch = gg::trim(head.out);
                const auto remote = ctx.gitMayFail({"config", "--get", "branch." + branch + ".remote"});
                const auto merge = ctx.gitMayFail({"config", "--get", "branch." + branch + ".merge"});
                if (!remote.ok() || !merge.ok())
                    throw MutationError{Outcome::Refused,
                                        "The branch " + branch + " has no upstream. Set one before you pull.", {}};
                const std::string remoteName = gg::trim(remote.out);
                std::string remoteBranch = gg::trim(merge.out);
                constexpr std::string_view headsPrefix = "refs/heads/";
                if (remote.ok() && merge.ok() && remoteName != "." && !remoteName.empty()
                    && remoteBranch.compare(0, headsPrefix.size(), headsPrefix) == 0) {
                    remoteBranch.erase(0, headsPrefix.size());
                    args.emplace_back("--no-tags");
                    args.push_back(remoteName);
                    args.push_back(remoteBranch);
                }
            }
            ctx.env.emplace_back("GIT_EDITOR", "true");
            ctx.git(args, {}, true);
            ctx.worktreeFollowsIndex = true;
            ctx.submodules = SubmoduleSync::Update;
        },
        [this, mode](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::LocalChanges) {
                Form f;
                f.title = "Stash and pull";
                f.message = "Local changes block the pull.\n\n" + e.message + "\n\nStash them, pull, and re-apply them?";
                f.buttons.push_back({"Stash and pull", [this, mode](Form&) { pull(mode, true); }});
                f.buttons.push_back({"Cancel", {}});
                m_session.app().dialogs().open(std::move(f));
                return;
            }
            handleDefault(e);
        },
        true);
}

std::string Actions::trackingOid(const std::string& remote, const std::string& branch) const
{
    for (const auto& r : m_session.snapshot()->remoteBranches)
        if (r.name == remote + "/" + branch)
            return r.target.hex();
    return {};
}

void Actions::push(const std::string& remote, const std::string& localBranch, const std::string& remoteBranch,
    bool setUpstream, bool forceWithLease, bool tags, std::string checkedOid, std::optional<std::string> leaseOid)
{
    run(tags ? "push tags to " + remote : "push " + localBranch + " to " + remote,
        [remote, localBranch, remoteBranch, setUpstream, forceWithLease, tags, checkedOid, leaseOid](MutationContext& ctx) {
            if (tags) {
                // The walk hides the remote tracking refs, so only commits not yet on the remote count.
                const auto names = ctx.git({"for-each-ref", "--format=%(refname)", "refs/tags"}).out;
                std::istringstream in(names);
                for (std::string name; std::getline(in, name);) {
                    const auto oid = ctx.gitMayFail({"rev-parse", "--verify", "-q", name + "^{commit}"});
                    if (oid.ok())
                        refuseConflicted(ctx, gg::trim(oid.out), {}, remote);
                }
            }
            std::string local = checkedOid; // the guard checks this oid and the push sends this oid
            std::string lease; // "" = the remote ref must not exist
            if (!tags) {
                if (local.empty())
                    local = gg::trim(ctx.git({"rev-parse", "--verify", "refs/heads/" + localBranch}).out);
                const auto remoteOid = ctx.gitMayFail({"rev-parse", "--verify", "-q", "refs/remotes/" + remote + "/" + remoteBranch});
                const std::string tracking = remoteOid.ok() ? gg::trim(remoteOid.out) : std::string();
                lease = leaseOid ? *leaseOid : tracking;
                // No tracking ref: hide the commits that any remote ref holds, not the whole history.
                const std::string hideRemote = tracking.empty() ? "*" : remote;
                refuseConflicted(ctx, local, tracking, hideRemote);
                const auto broken = gg::outgoing::brokenOutgoing(ctx.cwd(), local, hideRemote, tracking);
                if (!broken.empty()) {
                    std::string list;
                    for (const auto& c : broken) {
                        list += c.id + " " + c.subject + "\n";
                        for (const auto& f : c.files) {
                            std::string lines;
                            for (size_t i = 0; i < f.lines.size(); ++i)
                                lines += (i ? ", " : "") + std::to_string(f.lines[i]);
                            list += "    " + f.path + " line " + lines + "\n";
                        }
                    }
                    throw MutationError{Outcome::Refused, "The pushed commits left broken conflict markers", list};
                }
            }
            std::vector<std::string> args{"push", "--progress"};
            // The source is an oid, so git cannot set the upstream: do it after the push.
            if (forceWithLease)
                args.emplace_back("--force-with-lease=refs/heads/" + remoteBranch + ":" + lease);
            const std::string recurse = pushRecurseOption(ctx);
            if (!recurse.empty())
                args.push_back(recurse);
            args.push_back(remote);
            if (tags)
                args.emplace_back("--tags");
            else if (recurse.empty())
                args.push_back(local + ":refs/heads/" + remoteBranch);
            else {
                // shortcut: git passes the refspec to the submodule pushes and an oid is no ref there, so
                // a branch name goes out and only a recheck guards the move. Upgrade when git accepts oids.
                if (gg::trim(ctx.git({"rev-parse", "--verify", "refs/heads/" + localBranch}).out) != local)
                    throw MutationError{Outcome::Refused, "The branch moved after the check. Push again.", {}};
                args.push_back("refs/heads/" + localBranch + ":refs/heads/" + remoteBranch);
            }
            ctx.git(args, {}, true);
            if (setUpstream && !tags) {
                const bool ok = ctx.gitMayFail({"config", "branch." + localBranch + ".remote", remote}).ok()
                    && ctx.gitMayFail({"config", "branch." + localBranch + ".merge", "refs/heads/" + remoteBranch}).ok();
                if (!ok)
                    throw MutationError{Outcome::Refused, "The push worked but the upstream was not set. Set it in the branch menu", {}};
            }
        },
        [this, remote, localBranch, remoteBranch](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::Refused) {
                m_session.app().dialogs().pushRefused(m_session, e.message, e.detail);
                return;
            }
            if (e.outcome == Outcome::PushRejected) {
                Form f;
                f.title = "Push rejected";
                f.message = "The remote has commits you do not have (non-fast-forward).\n\n" + e.message;
                // The pull merges into the checked-out branch: for any other branch it would merge the wrong one.
                if (!localBranch.empty() && m_session.snapshot()->headBranch == localBranch)
                f.buttons.push_back({"Pull then push", [this, remote, localBranch, remoteBranch](Form&) {
                                         run("pull then push",
                                             [remote, localBranch, remoteBranch](MutationContext& ctx) {
                                                 ctx.env.emplace_back("GIT_EDITOR", "true");
                                                 ctx.git({"pull", "--progress", "--no-rebase", remote, remoteBranch}, {}, true);
                                                 const std::string pulled = gg::trim(ctx.git({"rev-parse", "--verify", "refs/heads/" + localBranch}).out);
                                                 refuseConflicted(ctx, pulled, {}, remote);
                                                 std::vector<std::string> pushArgs{"push", "--progress"};
                                                 const std::string recurse = pushRecurseOption(ctx);
                                                 if (!recurse.empty())
                                                     pushArgs.push_back(recurse);
                                                 pushArgs.push_back(remote);
                                                 // Submodule pushes need a ref name as the source; the oid is for a repo without them.
                                                 pushArgs.push_back((recurse.empty() ? pulled : "refs/heads/" + localBranch) + ":refs/heads/" + remoteBranch);
                                                 ctx.git(pushArgs, {}, true);
                                                 ctx.worktreeFollowsIndex = true;
                                                 ctx.submodules = SubmoduleSync::Update;
                                             },
                                             [this](const core::MutationFinishedEvent& pe) {
                                                 if (pe.outcome == Outcome::Refused)
                                                     m_session.app().dialogs().pushRefused(m_session, pe.message, pe.detail);
                                                 else
                                                     handleDefault(pe);
                                             },
                                             true, true, true, true); // the pull can merge on a detached HEAD
                                     }});
                f.buttons.push_back({"Force with lease...", [this, remote, localBranch, remoteBranch](Form&) {
                                         const std::string lease = trackingOid(remote, remoteBranch);
                                         Form confirm;
                                         confirm.title = "Force push";
                                         confirm.message = "Overwrite " + remote + "/" + remoteBranch
                                             + " with your branch? Commits only on the remote will be lost there "
                                               "(--force-with-lease refuses if the remote moved again).";
                                         confirm.buttons.push_back({"Force push", [this, remote, localBranch, remoteBranch, lease](Form&) {
                                                                        push(remote, localBranch, remoteBranch, false, true, false, {}, lease);
                                                                    }});
                                         confirm.buttons.back().danger = true;
                                         confirm.buttons.push_back({"Cancel", {}});
                                         m_session.app().dialogs().open(std::move(confirm));
                                     }});
                f.buttons.push_back({"Cancel", {}});
                m_session.app().dialogs().open(std::move(f));
                return;
            }
            handleDefault(e);
        },
        true);
}

// ---- stash -----------------------------------------------------------------------------------------

void Actions::stashPush(const std::string& message, bool keepIndex, bool untracked, bool stagedOnly,
    const std::vector<std::string>& paths, Callback done)
{
    run("stash push",
        [message, keepIndex, untracked, stagedOnly, paths](MutationContext& ctx) {
            std::vector<std::string> args{"stash", "push", "-q"};
            if (!message.empty()) {
                args.emplace_back("-m");
                args.push_back(message);
            }
            if (keepIndex)
                args.emplace_back("--keep-index");
            if (untracked)
                args.emplace_back("--include-untracked");
            if (stagedOnly)
                args.emplace_back("--staged");
            if (paths.empty())
                ctx.git(args);
            else
                gitWithPaths(ctx, std::move(args), paths);
            ctx.worktreeFollowsIndex = true;
        },
        std::move(done));
}

namespace {

// Refuses when stash@{index} is not the commit `id` (the list changed since the caller looked).
void requireStashAt(MutationContext& ctx, int index, const std::string& id)
{
    const auto r = ctx.gitMayFail({"rev-parse", "--verify", "-q", "stash@{" + std::to_string(index) + "}"});
    if (!r.ok() || gg::trim(r.out) != id)
        throw MutationError{Outcome::Refused, "The stash list changed; select the stash again", {}};
}

} // namespace

void Actions::stashApply(int index, const core::Oid& commit, bool pop, bool restoreIndex)
{
    const std::string ref = "stash@{" + std::to_string(index) + "}";
    const std::string id = commit.hex();
    run(std::string(pop ? "stash pop " : "stash apply ") + ref, [ref, id, index, pop, restoreIndex](MutationContext& ctx) {
        requireStashAt(ctx, index, id);
        std::vector<std::string> args{"stash", pop ? "pop" : "apply", "-q"};
        if (restoreIndex)
            args.emplace_back("--index");
        args.push_back(ref);
        ctx.worktreeFollowsIndex = true;
        ctx.git(args);
        ctx.submodules = SubmoduleSync::Update;
    });
}

void Actions::stashDrop(int index, const core::Oid& commit)
{
    const std::string ref = "stash@{" + std::to_string(index) + "}";
    const std::string id = commit.hex();
    run("stash drop " + ref, [ref, id, index](MutationContext& ctx) {
        requireStashAt(ctx, index, id);
        ctx.git({"stash", "drop", "-q", ref});
    });
}

namespace {

// Replaces stash@{index} (commit `oldId`) with commit `newSha` and reflog subject `subject`. Drops
// stash@{0}..stash@{index} and stores them back oldest first, so the order stays. On a failure the
// original list is restored.
void restoreStashAt(MutationContext& ctx, int index, const std::string& oldId, const std::string& newSha,
    const std::string& subject)
{
    // The stash list, newest first: sha and reflog subject.
    struct Entry {
        std::string sha, subject;
    };
    std::vector<Entry> entries;
    for (const auto& line : gg::splitLines(ctx.git({"stash", "list", "--format=%H%x00%gs"}).out)) {
        const auto nul = line.find('\0');
        if (nul != std::string::npos)
            entries.push_back({line.substr(0, nul), gg::trim(line.substr(nul + 1))});
    }
    if (index < 0 || static_cast<size_t>(index) >= entries.size() || entries[index].sha != oldId)
        throw MutationError{Outcome::Refused, "The stash list changed; select the stash again", {}};
    std::vector<Entry> removed(entries.begin(), entries.begin() + index + 1);
    removed[index] = {newSha, subject};
    // Any failure or cancel puts the original entries back, also when a drop fails half way.
    ctx.rollback.push_back([entries, index](MutationContext& c) {
        const size_t tail = entries.size() - static_cast<size_t>(index) - 1;
        const size_t now = gg::splitLines(c.gitMayFail({"stash", "list", "--format=%H"}).out).size();
        for (size_t i = tail; i < now; ++i)
            c.gitMayFail({"stash", "drop", "-q"});
        // A stopped last drop can leave the ref without its reflog; a store of the same commit would then log nothing.
        if (tail == 0)
            c.gitMayFail({"update-ref", "-d", "refs/stash"});
        for (int i = index; i >= 0; --i) {
            const auto r = c.gitMayFail({"stash", "store", "-m", entries[i].subject, entries[i].sha});
            if (!r.ok())
                return r.message();
        }
        return std::string();
    });
    for (int i = 0; i <= index; ++i)
        ctx.git({"stash", "drop", "-q"});
    for (size_t i = removed.size(); i-- > 0;) {
        const auto r = ctx.gitMayFail({"stash", "store", "-m", removed[i].subject, removed[i].sha});
        if (!r.ok())
            throw MutationError{Outcome::Failed, "Could not rewrite the stash list", r.message()};
    }
}

} // namespace

void Actions::stashReword(int index, const core::Oid& commit, const std::string& message, std::function<void()> saved)
{
    const std::string oldId = commit.hex();
    std::string text = message;
    if (!text.empty() && text.back() != '\n')
        text.push_back('\n');
    m_session.stashRewordPending(true);
    Session* session = &m_session;
    run(
        "reword stash@{" + std::to_string(index) + "}",
        [index, oldId, text](MutationContext& ctx) {
            // New stash commit: same tree, parents and author; only the message differs.
            const auto ids = gg::splitLines(ctx.git({"rev-parse", oldId + "^{tree}", oldId + "^@"}).out);
            std::vector<std::string> args{"commit-tree"};
            bool tree = true;
            for (const auto& line : ids) {
                const std::string id = gg::trim(line);
                if (id.empty())
                    continue;
                if (tree)
                    args.push_back(id);
                else {
                    args.emplace_back("-p");
                    args.push_back(id);
                }
                tree = false;
            }
            const auto who = gg::splitLines(ctx.git({"log", "-1", "--date=raw", "--format=%an%n%ae%n%ad", oldId}).out);
            if (who.size() >= 3) {
                ctx.env.emplace_back("GIT_AUTHOR_NAME", gg::trim(who[0]));
                ctx.env.emplace_back("GIT_AUTHOR_EMAIL", gg::trim(who[1]));
                ctx.env.emplace_back("GIT_AUTHOR_DATE", gg::trim(who[2]));
            }
            const std::string fresh = gg::trim(ctx.git(args, text).out);
            ctx.env.clear();

            restoreStashAt(ctx, index, oldId, fresh, text.substr(0, text.find('\n')));
            ctx.result = fresh;
        },
        [session, oldId, index, saved = std::move(saved)](const core::MutationFinishedEvent& e) {
            session->stashRewordPending(false);
            if (e.outcome == core::Outcome::Ok) {
                if (saved)
                    saved();
                session->stashRewordDone(oldId, e.result, index);
                return;
            }
            if (e.outcome != core::Outcome::Cancelled)
                session->app().showError(e.label, e.detail.empty() ? e.message : e.detail);
        });
}

void Actions::stashRename(int index, const core::Oid& commit, const std::string& subject)
{
    const std::string oldId = commit.hex();
    run("rename stash@{" + std::to_string(index) + "}", [index, oldId, subject](MutationContext& ctx) {
        // The same commit is stored again: only the stash list message changes.
        restoreStashAt(ctx, index, oldId, oldId, subject);
    });
}

void Actions::stashClear()
{
    run("stash clear", [](MutationContext& ctx) { ctx.git({"stash", "clear"}); });
}

void Actions::stashBranch(int index, const core::Oid& commit, const std::string& branch)
{
    const std::string ref = "stash@{" + std::to_string(index) + "}";
    const std::string id = commit.hex();
    run("branch " + branch + " from " + ref, [ref, id, index, branch](MutationContext& ctx) {
        requireStashAt(ctx, index, id);
        ctx.git({"stash", "branch", "--", branch, ref});
        ctx.worktreeFollowsIndex = true;
        ctx.submodules = SubmoduleSync::Update;
    });
}

void Actions::stashApplyFile(int index, const core::Oid& commit, const std::string& path)
{
    const std::string ref = "stash@{" + std::to_string(index) + "}";
    const std::string id = commit.hex();
    run("apply " + path + " from " + ref, [ref, id, index, path](MutationContext& ctx) {
        requireStashAt(ctx, index, id);
        ctx.git(withPath({"restore", "--source=" + ref, "--worktree"}, path));
    });
}

// ---- in-progress operations --------------------------------------------------------------------------

namespace {

std::string operationCommand(core::RepoState s)
{
    switch (s) {
    case core::RepoState::Merging: return "merge";
    case core::RepoState::RebasingInteractive:
    case core::RepoState::Rebasing: return "rebase";
    case core::RepoState::Applying: return "am";
    case core::RepoState::CherryPicking: return "cherry-pick";
    case core::RepoState::Reverting: return "revert";
    case core::RepoState::Bisecting: return "bisect";
    default: return {};
    }
}

} // namespace

void Actions::continueOperation()
{
    const auto snap = m_session.snapshot();
    const std::string cmd = operationCommand(snap->state);
    if (cmd == "merge")
        return commitMerge(false, {});
    run(cmd + " --continue", [cmd](MutationContext& ctx) {
        if (cmd == "rebase")
            return rebaseStep(ctx, {"--continue"});
        ctx.env.emplace_back("GIT_EDITOR", "true");
        ctx.git({cmd, "--continue"});
        ctx.worktreeFollowsIndex = true;
        ctx.submodules = SubmoduleSync::Update;
    }, [this](const core::MutationFinishedEvent& e) { onRebaseStep(e); }, false, true, true, true);
}

bool noteRefusedMergeCommit(MutationContext& ctx, const std::string& output)
{
    const fs::path dir = fs::absolute(git_repository_path(ctx.repo()));
    if (!fs::exists(dir / "MERGE_HEAD"))
        return false;
    // A failed ls-files does not prove that nothing is unmerged.
    const auto unmerged = ctx.gitMayFail({"ls-files", "-u"});
    if (!unmerged.ok() || !unmerged.out.empty())
        return false;
    std::ifstream in(dir / "MERGE_MSG", std::ios::binary);
    const std::string message{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    ctx.result = "merge-refused\n" + message;
    ctx.info = output;
    return true;
}

void Actions::commitMerge(bool write, const std::string& message)
{
    run("merge --continue", [write, message](MutationContext& ctx) {
        ctx.env.emplace_back("GIT_EDITOR", "true");
        if (write) {
            const fs::path file = fs::absolute(git_repository_path(ctx.repo())) / "MERGE_MSG";
            if (const auto ec = gg::writeFileAtomic(file, message))
                throw MutationError{Outcome::Failed, "cannot write " + file.string() + ": " + ec.message(), {}};
        }
        const auto r = ctx.gitMayFail({"commit", "--no-edit", "-q"});
        // The merge state stays when a hook refuses the commit (no rollback).
        if (!r.ok()) {
            if (noteRefusedMergeCommit(ctx, r.err + r.out))
                return;
            const std::string all = r.err + r.out;
            throw MutationError{core::classifyFailure(all), r.message(), all};
        }
        ctx.worktreeFollowsIndex = true;
        ctx.submodules = SubmoduleSync::Update;
    }, [this](const core::MutationFinishedEvent& e) { onMergeStep(e); }, false, true, true, true);
}

void Actions::onMergeStep(const core::MutationFinishedEvent& e)
{
    static const std::string tag = "merge-refused\n";
    if (e.outcome != Outcome::Ok || e.result.rfind(tag, 0) != 0)
        return onRebaseStep(e);
    Form f;
    f.title = "The merge commit was refused";
    f.message = e.message;
    Field msg{Field::Multiline, "message", "Message", e.result.substr(tag.size())};
    f.add(std::move(msg));
    Session* s = &m_session;
    f.buttons.push_back({"Commit merge", [s](Form& form) { s->actions().commitMerge(true, form.text("message")); }});
    f.buttons.push_back({"Edit later", {}});
    FormButton abort{"Abort merge", [s](Form&) { s->actions().abortOperation(); }};
    abort.danger = true;
    f.buttons.push_back(std::move(abort));
    m_session.app().dialogs().open(std::move(f));
}

void Actions::skipOperation()
{
    const auto snap = m_session.snapshot();
    const std::string cmd = operationCommand(snap->state);
    run(cmd + " --skip", [cmd](MutationContext& ctx) {
        if (cmd == "rebase")
            return rebaseStep(ctx, {"--skip"});
        ctx.env.emplace_back("GIT_EDITOR", "true");
        if (cmd == "bisect")
            ctx.git({"bisect", "skip"});
        else
            ctx.git({cmd, "--skip"});
        ctx.worktreeFollowsIndex = true;
        ctx.submodules = SubmoduleSync::Update;
    }, [this](const core::MutationFinishedEvent& e) { onRebaseStep(e); }, false, true, true, true);
}

void Actions::abortOperation()
{
    const auto snap = m_session.snapshot();
    const std::string cmd = operationCommand(snap->state);
    run(cmd + " --abort", [cmd](MutationContext& ctx) {
        if (cmd == "rebase")
            return rebaseStep(ctx, {"--abort"});
        if (cmd == "bisect")
            ctx.git({"bisect", "reset"});
        else
            ctx.git({cmd, "--abort"});
        ctx.worktreeFollowsIndex = true;
        ctx.submodules = SubmoduleSync::Update;
    });
}

void Actions::takeSide(const std::vector<std::string>& paths, Side side)
{
    run(side == Side::Ours ? "take ours" : "take theirs", [paths, side](MutationContext& ctx) {
        gitWithPaths(ctx, {"checkout", side == Side::Ours ? "--ours" : "--theirs"}, paths);
        gitWithPaths(ctx, {"add"}, paths);
    });
}

void Actions::commitWithConflicts()
{
    const auto snap = m_session.snapshot();
    const auto status = m_session.status();
    if (!status)
        return;
    const std::string cmd = operationCommand(snap->state);
    std::vector<std::string> paths;
    for (const auto& e : status->conflicted)
        if (!e.firstClass)
            paths.push_back(e.path);
    run("commit with conflicts", [cmd, paths](MutationContext& ctx) {
        // Text-only: write diff3 regions from stages 1–3 (base, ours, theirs), stage, finish.
        // Sides are labelled from the operation's own state: ours is HEAD, theirs whichever of
        // MERGE_HEAD/CHERRY_PICK_HEAD/REVERT_HEAD/REBASE_HEAD is present, base a plain "base".
        const fs::path gitDir = git_repository_path(ctx.repo());
        std::string oursLabel;
        git_oid head;
        if (git_reference_name_to_id(&head, ctx.repo(), "HEAD") == 0)
            oursLabel = commitLabel(ctx.repo(), head);
        git_error_clear();
        std::string theirsLabel;
        for (const char* name : {"MERGE_HEAD", "CHERRY_PICK_HEAD", "REVERT_HEAD", "REBASE_HEAD"}) {
            theirsLabel = headFileLabel(ctx.repo(), gitDir, name);
            if (!theirsLabel.empty())
                break;
        }
        std::vector<std::pair<std::string, std::string>> contents;
        for (const auto& p : paths) {
            // A file with no conflict marker line was resolved by hand: keep it, only stage it.
            std::string current;
            if (!gg::readFile(ctx.cwd() / p, current))
                throw MutationError{Outcome::Failed, "cannot read " + p, {}};
            auto options = gg::conflicts::writeOptions(ctx.repo(), p);
            bool marked = false; // a line of markerSize or more "<", then a space or the line end
            for (size_t at = 0; at < current.size() && !marked;) {
                size_t run = 0;
                while (at + run < current.size() && current[at + run] == '<')
                    ++run;
                const size_t after = at + run;
                marked = run >= static_cast<size_t>(options.markerSize)
                    && (after == current.size() || current[after] == ' ' || current[after] == '\r' || current[after] == '\n');
                const size_t eol = current.find('\n', at);
                at = eol == std::string::npos ? current.size() : eol + 1;
            }
            if (!marked)
                continue;
            auto stage = [&](int n) {
                const auto r = ctx.gitMayFail({"show", ":" + std::to_string(n) + ":" + p});
                return r.ok() ? std::optional<std::string>(r.out) : std::nullopt;
            };
            const auto base = stage(1);
            const auto ours = stage(2);
            const auto theirs = stage(3);
            if (!ours || !theirs)
                throw MutationError{Outcome::Refused, p + ": modify/delete conflicts must be resolved first", {}};
            if (gg::markers::looksBinary(*ours) || gg::markers::looksBinary(*theirs)
                || (base && gg::markers::looksBinary(*base)))
                throw MutationError{Outcome::Refused, p + " is binary: resolve binary conflicts first", {}};
            options.sideLabels = {oursLabel, theirsLabel};
            options.baseLabels = {"base"};
            contents.emplace_back(p, gg::markers::mergeFiles(base.value_or(""), *ours, *theirs, options));
        }
        for (const auto& [p, text] : contents) {
            if (const auto ec = gg::writeFileAtomic(ctx.cwd() / p, text))
                throw MutationError{Outcome::Failed, "cannot write " + p + ": " + ec.message(), {}};
        }
        if (!paths.empty()) {
            gitWithPaths(ctx, {"add"}, paths);
            // The files hold the stored form (LF). Write each again in the working form (core.autocrlf, eol).
            // `checkout-index -f` skips a file whose stat data matches the new index entry.
            for (const auto& p : paths) {
                const std::string worktree = ctx.git({"cat-file", "--filters", ":0:" + p}).out;
                if (const auto ec = gg::writeFileAtomic(ctx.cwd() / p, worktree))
                    throw MutationError{Outcome::Failed, "cannot write " + p + ": " + ec.message(), {}};
            }
            // The size of each file changed: add again (same blob) to refresh the stat data in the index.
            gitWithPaths(ctx, {"add"}, paths);
        }
        if (cmd == "rebase")
            return rebaseStep(ctx, {"--continue"});
        ctx.env.emplace_back("GIT_EDITOR", "true");
        if (cmd == "merge" || cmd.empty())
            ctx.git({"commit", "--no-edit", "-q", "--no-verify"});
        else
            ctx.git({cmd, "--continue"});
        ctx.worktreeFollowsIndex = true;
        ctx.submodules = SubmoduleSync::Update;
    }, [this](const core::MutationFinishedEvent& e) { onRebaseStep(e); }, false, true, true, true);
}

void Actions::saveMergeMessage(const std::string& message)
{
    const auto snap = m_session.snapshot();
    const fs::path file = snap->gitDir / "MERGE_MSG";
    run("edit merge message", [file, message](MutationContext&) {
        if (const auto ec = gg::writeFileAtomic(file, message))
            throw MutationError{Outcome::Failed, "cannot write " + file.string() + ": " + ec.message(), {}};
    }, {}, false, false);
}

// ---- undo ------------------------------------------------------------------------------------------

namespace {

std::string headCommit(MutationContext& ctx)
{
    return gg::trim(ctx.gitMayFail({"rev-parse", "-q", "--verify", "HEAD"}).out);
}

} // namespace

void Actions::undo(bool redo)
{
    run(redo ? "redo" : "undo",
        [redo, rewrite = m_session.lastRewrite()](MutationContext& ctx) {
            const std::string headBefore = headCommit(ctx);
            const auto r = gg::undo(ctx.repo(), redo, "ggui");
            if (r.nothing)
                throw MutationError{Outcome::Refused, redo ? "Nothing to redo" : "Nothing to undo", {}};
            if (!r.ok)
                // detail = the refused operation, so "Stash and undo" restores that one (the stash
                // itself becomes the newest operation).
                throw MutationError{r.wouldLoseData ? Outcome::LocalChanges : Outcome::Refused, r.error,
                    r.wouldLoseData ? r.target : r.error};
            ctx.info = r.label;
            // A moved HEAD carries the files along (not the submodule working trees).
            if (headCommit(ctx) != headBefore)
                ctx.submodules = SubmoduleSync::Update;
            // Undo of a rewrite: the new commit left HEAD's history and the old one is back.
            if (!redo && !rewrite.first.empty()
                && !ctx.gitMayFail({"merge-base", "--is-ancestor", rewrite.second, "HEAD"}).ok()
                && ctx.gitMayFail({"merge-base", "--is-ancestor", rewrite.first, "HEAD"}).ok())
                ctx.result = rewrite.first;
        },
        [this, redo, rewrite = m_session.lastRewrite()](const core::MutationFinishedEvent& e) {
            if (e.outcome == Outcome::Ok && !e.result.empty())
                m_session.commitRewritten(rewrite.second, e.result);
            if (e.outcome == Outcome::LocalChanges) {
                const std::string target = e.detail;
                Form f;
                f.title = "Undo would lose changes";
                f.message = "Restoring the working tree would overwrite local changes:\n\n" + e.message
                    + "\n\nStash them first?";
                f.buttons.push_back({redo ? "Stash and redo" : "Stash and undo", [this, redo, target](Form&) {
                                         stashPush("ggui: before " + std::string(redo ? "redo" : "undo"), false, true, false,
                                             {}, [this, target](const core::MutationFinishedEvent& s) {
                                                 if (s.outcome == Outcome::Ok)
                                                     restore(target);
                                                 else
                                                     handleDefault(s);
                                             });
                                     }});
                f.buttons.push_back({"Cancel", {}});
                m_session.app().dialogs().open(std::move(f));
                return;
            }
            handleDefault(e);
        },
        false, false);
}

void Actions::restore(const std::string& operationId)
{
    run("restore",
        [operationId](MutationContext& ctx) {
            const std::string headBefore = headCommit(ctx);
            const auto r = gg::undo(ctx.repo(), false, "ggui", operationId);
            if (!r.ok)
                throw MutationError{r.wouldLoseData ? Outcome::LocalChanges : Outcome::Refused, r.error, r.error};
            ctx.info = r.label;
            if (headCommit(ctx) != headBefore)
                ctx.submodules = SubmoduleSync::Update;
        },
        {}, false, false);
}

namespace {

// A ref value for the restore dialog: the short ID, "none" for the null id, the branch for "ref:...".
std::string restoreValue(const std::string& v)
{
    if (v.rfind("ref:", 0) == 0) {
        const std::string name = gg::trim(v.substr(4));
        return name.rfind("refs/heads/", 0) == 0 ? name.substr(11) : name;
    }
    return v.find_first_not_of('0') == std::string::npos ? std::string("none") : v.substr(0, 10);
}

} // namespace

void Actions::confirmRestore(const std::string& operationId)
{
    run("restore preview",
        [operationId](MutationContext& ctx) {
            gg::UndoPreview p;
            const auto r = gg::undo(ctx.repo(), false, "ggui", operationId, &p);
            if (!r.ok)
                throw MutationError{Outcome::Refused, r.error, r.error};
            if (p.refs.empty() && p.worktrees.empty() && !p.tree)
                throw MutationError{Outcome::Refused, "Nothing to restore.", {}};
            ctx.info = "Restore " + r.label.substr(r.label.find(' ') + 1) + "? These refs move:\n";
            for (const auto& m : p.refs)
                ctx.info += "\n" + m.ref + ": " + restoreValue(m.from) + " -> " + restoreValue(m.to);
            for (const auto& w : p.worktrees) {
                const bool removed = w.action == "remove";
                if (removed || w.action == "add")
                    ctx.info += "\nWorktree " + w.path + (removed ? " is removed" : " is added back");
            }
            if (p.tree)
                ctx.info += "\n\nThe working tree and the index change too.";
        },
        [this, operationId](const core::MutationFinishedEvent& e) {
            Form f;
            f.title = "Restore operation";
            f.message = e.message;
            if (e.outcome == Outcome::Ok) {
                f.buttons.push_back({"Restore", [this, operationId](Form&) { restore(operationId); }});
                f.buttons.back().danger = true;
                f.buttons.push_back({"Cancel", {}});
            } else if (e.outcome == Outcome::Refused) {
                f.buttons.push_back({"Close", {}});
            } else {
                handleDefault(e);
                return;
            }
            m_session.app().dialogs().open(std::move(f));
        },
        false, false, false);
}

// ---- external tools -----------------------------------------------------------------------------------

void Actions::openInEditor(const std::string& path)
{
    // The Network queue keeps the tool off the mutation worker. It is no fetch: do not mark the remote tags stale.
    const auto id = run("open " + path,
        [path](MutationContext& ctx) {
            const std::string editor = gg::trim(ctx.git({"var", "GIT_EDITOR"}).out);
            ctx.env.clear();
            gg::RunRequest r;
            r.args = {"sh", "-c", editor + " \"$@\"", editor, "./" + path}; // "./": a name such as `-x` or `+cmd` is no option
            r.cwd = ctx.cwd();
            r.gitEnvironment = false;
            r.cLocale = false;
            const auto res = gg::run(r);
            if (!res.ok())
                throw MutationError{Outcome::Failed, res.message(), res.err};
        },
        {}, true, false);
    m_networkRuns.erase(id);
}

void Actions::externalDiff(const std::string& path, const std::vector<std::string>& revs)
{
    const auto id = run("external diff " + path,
        [path, revs](MutationContext& ctx) {
            std::vector<std::string> args{"difftool", "-y"};
            args.insert(args.end(), revs.begin(), revs.end());
            ctx.git(withPath(std::move(args), path));
        },
        {}, true, false);
    m_networkRuns.erase(id);
}

void Actions::mergeTool(const std::string& path)
{
    const auto id = run("merge tool " + path, [path](MutationContext& ctx) { ctx.git(mergeToolArgs(path)); }, {}, true,
        false);
    m_networkRuns.erase(id);
}

} // namespace ggui
