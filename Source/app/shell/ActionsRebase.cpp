// Native interactive rebase (product spec §4.13 execution 2, §4.10 native): `git rebase -i` fed
// through `git gg sequence-editor`, and the steps that move a stopped rebase on.
#include "shell/Actions.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "util/Env.hpp"

#include <libgg/Git2.hpp>
#include <libgg/GitRunner.hpp>
#include <libgg/Keep.hpp>
#include <libgg/Todo.hpp>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>

namespace ggui {

namespace fs = std::filesystem;
using core::MutationContext;
using core::MutationError;
using core::Outcome;
using core::SubmoduleSync;

namespace {

// `git gg sequence-editor` next to ggui, as a shell command (git appends the file).
std::string sequenceEditorCommand()
{
    fs::path gitGg = fs::path(executableDir()) / "git-gg";
#ifdef _WIN32
    gitGg += ".exe";
#endif
    std::string quoted = "'";
    for (const char c : gitGg.generic_string())
        quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
    return quoted + "' sequence-editor";
}

std::string readText(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

// git's first lines of output, for messages.
std::string gitMessage(const gg::RunResult& res)
{
    const auto lines = gg::splitLines(gg::trim(res.err.empty() ? res.out : res.err));
    std::string text;
    for (size_t i = 0; i < lines.size() && i < 8; ++i)
        text += (i ? "\n" : "") + lines[i];
    return text;
}

// git's version as major * 100 + minor (2.38 → 238).
int gitVersion(MutationContext& ctx)
{
    const auto res = ctx.git({"version"});
    int major = 0, minor = 0;
    const auto pos = res.out.find_first_of("0123456789");
    if (pos != std::string::npos)
        std::sscanf(res.out.c_str() + pos, "%d.%d", &major, &minor);
    return major * 100 + minor;
}

void useSequenceEditor(MutationContext& ctx, const fs::path& dir)
{
    const std::string editor = sequenceEditorCommand();
    ctx.env.emplace_back("GIT_SEQUENCE_EDITOR", editor);
    ctx.env.emplace_back("GIT_EDITOR", editor);
    ctx.env.emplace_back("GG_SEQUENCE_DIR", dir.string());
}

// After a git command that may have finished the rebase: the prepared messages go with it.
void dropPreparedIfFinished(git_repository* repo)
{
    if (gg::native::rebaseIdentity(repo).empty())
        gg::native::discardPrepared(repo);
}

// `k` is not `head` and not an ancestor of it. An error counts as "do not know": false.
bool notAncestor(git_repository* repo, const std::string& k, const std::string& head)
{
    if (k == head)
        return false;
    const auto a = gg::git2::fromHex(k), b = gg::git2::fromHex(head);
    if (!a || !b)
        return false;
    const int r = git_graph_descendant_of(repo, &*b, &*a);
    git_error_clear();
    return r == 0;
}

// `k` is `origHead` or an ancestor of it. An error counts as "do not know": false.
bool fromOrigHead(git_repository* repo, const std::string& k, const std::string& origHead)
{
    if (k == origHead)
        return true;
    const auto a = gg::git2::fromHex(k), b = gg::git2::fromHex(origHead);
    return a && b && gg::git2::isAncestorOrSame(repo, *a, *b);
}

// A finished native rebase replaced the kept commits of its todo list (`replayed`: the ids of its
// commit and merge rows, maybe abbreviated) that the tip before the rebase (`origHead`) reaches and
// that the new HEAD does not reach: their keep refs go in the same operation, so that Undo keeps
// them again. A row that names a kept commit of another history copied it: that keep ref stays.
// Nothing for an empty list, an empty `origHead` or a rebase still in progress; the new tip gets
// its keep ref from the maintenance of the operation. A deletion that fails is not fatal.
void dropReplacedKeep(MutationContext& ctx, const std::vector<std::string>& replayed, const std::string& origHead)
{
    git_repository* repo = ctx.repo();
    if (replayed.empty() || origHead.empty() || !gg::native::rebaseIdentity(repo).empty())
        return;
    const auto rev = ctx.gitMayFail({"rev-parse", "HEAD"});
    if (!rev.ok())
        return;
    const std::string head = gg::trim(rev.out);
    for (const auto& k : gg::keep::read(repo)) {
        const bool named = std::any_of(replayed.begin(), replayed.end(),
            [&](const std::string& c) { return c.size() >= 7 && k.rfind(c, 0) == 0; });
        if (named && fromOrigHead(repo, k, origHead) && notAncestor(repo, k, head))
            ctx.gitMayFail({"update-ref", "-d", gg::keep::refName(k), k});
    }
}

} // namespace

// `git rebase <args>` for a stopped rebase (Continue, Skip, Abort, Amend and continue, Commit
// with conflicts). Git's editor gets the messages typed in the todo editor for this rebase, or
// keeps git's own text. Stopping again further on (the next edit, break, failing exec or
// conflict) is not an error: git's message comes back as information.
void rebaseStep(MutationContext& ctx, std::vector<std::string> args)
{
    git_repository* repo = ctx.repo();
    const fs::path done = fs::path(git_repository_path(repo)) / "rebase-merge" / "done";
    const std::string doneBefore = readText(done);
    const auto replayedBefore = gg::native::replayedCommits(repo);
    const std::string origHead = gg::trim(readText(fs::path(git_repository_path(repo)) / "rebase-merge" / "orig-head"));
    const bool aborts = std::find(args.begin(), args.end(), "--abort") != args.end();
    if (gg::native::preparedFor(repo))
        useSequenceEditor(ctx, gg::native::stateDir(repo));
    else
        ctx.env.emplace_back("GIT_EDITOR", "true");
    args.insert(args.begin(), "rebase");
    const auto res = ctx.gitMayFail(args);
    ctx.worktreeFollowsIndex = true;
    dropPreparedIfFinished(repo);
    const bool stopped = !gg::native::rebaseIdentity(repo).empty();
    if (res.ok()) {
        ctx.submodules = SubmoduleSync::Update;
        if (stopped)
            ctx.info = gitMessage(res);
        else if (replayedBefore && !aborts)
            dropReplacedKeep(ctx, *replayedBefore, origHead);
        return;
    }
    if (stopped && readText(done) != doneBefore) {
        ctx.info = gitMessage(res);
        ctx.submodules = SubmoduleSync::Update;
        return;
    }
    const std::string all = res.err + res.out;
    throw MutationError{core::classifyFailure(all), gitMessage(res), all};
}

void Actions::nativeRebase(NativeRebase request, Callback done)
{
    run(
        "interactive rebase (git rebase -i)",
        [request](MutationContext& ctx) {
            git_repository* repo = ctx.repo();
            if (request.checkTip) {
                git_oid now;
                const std::string ref = request.tipRef.empty() ? std::string("HEAD") : request.tipRef;
                const bool found = git_reference_name_to_id(&now, repo, ref.c_str()) == 0;
                git_error_clear();
                if (!found || gg::git2::toHex(now) != request.tip)
                    throw MutationError{Outcome::Refused,
                        (ref.rfind("refs/heads/", 0) == 0 ? ref.substr(11) : ref)
                            + " moved since the list was read; open the editor again",
                        {}};
            }
            const int version = gitVersion(ctx);
            if (request.updateRefs && version < 238)
                throw MutationError{Outcome::Refused,
                    "update-ref rows need git 2.38 or newer: turn off Update refs (or remove the rows), or run the "
                    "list in memory",
                    {}};
            // The tip that the rebase starts from: `request.tip` is its orig-head (HEAD, the branch that
            // git switches to first, where no kept commit is replaced, or the revision that git detaches
            // at first).
            std::string origHead = request.tip;
            if (origHead.empty()) {
                const auto rev = ctx.gitMayFail({"rev-parse", "HEAD"});
                origHead = rev.ok() ? gg::trim(rev.out) : std::string();
            }
            // git 2.45 renamed --empty=ask to stop (ask still works, with a warning).
            const std::string empty = request.empty == "stop" && version < 245 ? "ask" : request.empty;
            const fs::path dir = gg::native::stateDir(repo);
            std::string error;
            if (!gg::native::writePrepared(dir, request.prepared, error))
                throw MutationError{Outcome::Failed, error, {}};
            // --root makes a "squash-onto" commit on the empty tree without writing that tree:
            // write it, so the repository stays complete (git fsck).
            if (std::find(request.args.begin(), request.args.end(), "--root") != request.args.end())
                ctx.git({"mktree"}, "");
            useSequenceEditor(ctx, dir);
            std::vector<std::string> args{"rebase", "-i", "--empty=" + empty};
            args.insert(args.end(), request.args.begin(), request.args.end());
            const auto res = ctx.gitMayFail(args);
            ctx.worktreeFollowsIndex = true;
            const std::string identity = gg::native::rebaseIdentity(repo);
            if (!identity.empty()) {
                // Stopped: the messages stay for the Continue steps of this rebase.
                gg::native::Prepared prepared = request.prepared;
                prepared.identity = identity;
                if (!gg::native::writePrepared(dir, prepared, error))
                    ctx.warning = "Typed messages are not saved for Continue: " + error;
                ctx.result = "stopped";
                ctx.info = gitMessage(res);
                ctx.submodules = SubmoduleSync::Update;
                return;
            }
            dropPreparedIfFinished(repo);
            if (!res.ok()) {
                const std::string all = res.err + res.out;
                throw MutationError{core::classifyFailure(all), gitMessage(res), all};
            }
            // Finished in one step: there is no rebase-merge/ to read, the rows are the list written.
            // The todo was prepared and validated before the run: parse errors are ignored on purpose.
            dropReplacedKeep(ctx, gg::todo::replayedCommits(gg::todo::parse(request.prepared.todo, nullptr, gg::todo::commentChar(repo))), origHead);
            ctx.submodules = SubmoduleSync::Update;
        },
        std::move(done), false, true, true, true);
}

void Actions::amendAndContinue()
{
    run("amend and continue the rebase", [](MutationContext& ctx) {
        const auto staged = ctx.gitMayFail({"diff", "--cached", "--quiet"});
        if (!staged.ok()) {
            ctx.env.emplace_back("GIT_EDITOR", "true");
            ctx.git({"commit", "--amend", "--no-edit", "-q"});
            ctx.env.clear();
        }
        rebaseStep(ctx, {"--continue"});
    }, [this](const core::MutationFinishedEvent& e) { onRebaseStep(e); }, false, true, true, true);
}

void Actions::editRemainingTodo(std::string expected, std::string todo, std::map<std::string, std::string> messages,
    Callback done)
{
    run(
        "edit the remaining rebase todo",
        [expected, todo, messages](MutationContext& ctx) {
            git_repository* repo = ctx.repo();
            const std::string identity = gg::native::rebaseIdentity(repo);
            const fs::path file = fs::path(git_repository_path(repo)) / "rebase-merge" / "git-rebase-todo";
            if (identity.empty() || readText(file) != expected)
                throw MutationError{Outcome::Refused,
                    "The rebase moved on since the todo was read; open Edit remaining todo again", {}};
            // Messages typed earlier for this rebase stay; the new ones replace them.
            gg::native::Prepared prepared = gg::native::preparedFor(repo).value_or(gg::native::Prepared{});
            for (const auto& [commit, message] : messages)
                prepared.messages[commit] = message;
            prepared.identity = identity;
            prepared.todo = todo;
            const fs::path dir = gg::native::stateDir(repo);
            std::string error;
            if (!gg::native::writePrepared(dir, prepared, error))
                throw MutationError{Outcome::Failed, error, {}};
            useSequenceEditor(ctx, dir);
            ctx.git({"rebase", "--edit-todo"});
            // Only git-rebase-todo is ggui's to hand over once.
            prepared.todo.clear();
            if (!gg::native::writePrepared(dir, prepared, error))
                ctx.warning = "Typed messages are not saved for Continue: " + error;
        },
        std::move(done));
}

void Actions::onRebaseStep(const core::MutationFinishedEvent& e)
{
    if (e.outcome == Outcome::Ok && !e.message.empty())
        m_session.app().notify(App::Notice::Info, "Interactive rebase stopped", e.message);
    else
        handleDefault(e);
}

} // namespace ggui
