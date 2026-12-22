#include "Readers.hpp"
#include "History.hpp"
#include "StatusPorcelain.hpp"

#include <memory>
#include <libgg/Files.hpp>
#include <libgg/Keep.hpp>
#include <libgg/Todo.hpp>

#include <libgg/Markers.hpp>

#include <libgg/Conflicts.hpp>
#include <libgg/GitRunner.hpp>
#include <libgg/Thread.hpp>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_set>

namespace ggui::core {

using namespace gg::git2;
namespace fs = std::filesystem;

Oid toOid(const git_oid& oid)
{
    return Oid::fromBytes(oid.id, oid.type == GIT_OID_SHA256 ? 32 : 20);
}

git_oid toGit(const Oid& oid)
{
    git_oid out;
    std::memset(&out, 0, sizeof(out));
    git_oid_fromraw(&out, oid.bytes.data(), oid.size == 32 ? GIT_OID_SHA256 : GIT_OID_SHA1);
    return out;
}

namespace {

constexpr std::uint64_t kMaxTextBytes = 2 * 1024 * 1024;
// A file modified less than this before it was read can change again with the same mtime.
constexpr std::chrono::seconds kRacyWindow{2};

std::string readFileText(const fs::path& p)
{
    return gg::readFile(p).value_or("");
}

std::string stripPrefix(const std::string& s, const std::string& prefix)
{
    return s.rfind(prefix, 0) == 0 ? s.substr(prefix.size()) : s;
}

int readInt(const fs::path& p)
{
    const std::string s = gg::trim(readFileText(p));
    return std::atoi(s.c_str());
}

// "ref: refs/heads/x" → x ; "<oid>" → "" (detached, the id in `oid`)
std::string headFileBranch(const fs::path& headFile, Oid& oid)
{
    const std::string s = gg::trim(readFileText(headFile));
    if (s.rfind("ref: ", 0) == 0)
        return stripPrefix(s.substr(5), "refs/heads/");
    oid = Oid::fromHex(s);
    return {};
}

std::vector<RebaseStep> rebaseSteps(const std::string& text, const std::string& comment)
{
    std::vector<RebaseStep> out;
    // The todo is git's own, read for display: parse errors are ignored on purpose.
    for (const auto& item : gg::todo::parse(text, nullptr, comment).items) {
        RebaseStep step;
        step.action = gg::todo::actionName(item.action);
        if (item.isCommit()) {
            if (item.fixup != gg::todo::FixupMessage::None)
                step.action += item.fixup == gg::todo::FixupMessage::Use ? " -C" : " -c";
            step.commit = item.commit;
            step.text = item.subject;
        } else if (item.action == gg::todo::Action::Merge) {
            if (!item.commit.empty() && item.fixup != gg::todo::FixupMessage::None) {
                step.action += item.fixup == gg::todo::FixupMessage::Use ? " -C" : " -c";
                step.commit = item.commit;
            }
            step.text = item.arg + (item.subject.empty() ? "" : " # " + item.subject);
        } else {
            step.text = item.arg;
        }
        out.push_back(std::move(step));
    }
    return out;
}

RebaseProgress readRebaseProgress(git_repository* repo, const fs::path& dir)
{
    RebaseProgress p;
    const std::string comment = gg::todo::commentChar(repo);
    p.done = rebaseSteps(readFileText(dir / "done"), comment);
    p.todoText = readFileText(dir / "git-rebase-todo");
    p.remaining = rebaseSteps(p.todoText, comment);
    p.headName = gg::trim(readFileText(dir / "head-name"));
    // Lines written without the subject (older git, or a todo typed that way): the commit's.
    for (auto* steps : {&p.done, &p.remaining})
        for (auto& step : *steps) {
            if (step.commit.empty() || !step.text.empty())
                continue;
            git_object* raw = nullptr;
            if (git_revparse_single(&raw, repo, (step.commit + "^{commit}").c_str()) == 0) {
                Object obj(raw);
                const char* summary = git_commit_summary(reinterpret_cast<git_commit*>(obj.get()));
                step.text = summary ? summary : "";
                step.commit = toHex(*git_object_id(obj.get()));
            }
            git_error_clear();
        }
    return p;
}

} // namespace

RepoState detectState(git_repository* repo, std::string& detail)
{
    detail.clear();
    const fs::path gitDir = git_repository_path(repo);
    std::error_code ec;
    if (fs::exists(gitDir / "rebase-merge", ec)) {
        const int done = readInt(gitDir / "rebase-merge" / "msgnum");
        const int end = readInt(gitDir / "rebase-merge" / "end");
        if (end > 0)
            detail = std::to_string(done) + "/" + std::to_string(end);
        // git >= 2.26 runs every merge-backend rebase (plain git rebase too) as an interactive
        // one: rebase-merge/interactive always exists, and so does the todo.
        return RepoState::RebasingInteractive;
    }
    if (fs::exists(gitDir / "rebase-apply", ec)) {
        const int next = readInt(gitDir / "rebase-apply" / "next");
        const int last = readInt(gitDir / "rebase-apply" / "last");
        if (last > 0)
            detail = std::to_string(next) + "/" + std::to_string(last);
        // git am keeps `applying` here; a rebase with the apply backend keeps `rebasing`.
        return fs::exists(gitDir / "rebase-apply" / "applying", ec) ? RepoState::Applying : RepoState::Rebasing;
    }
    if (fs::exists(gitDir / "MERGE_HEAD", ec))
        return RepoState::Merging;
    if (fs::exists(gitDir / "CHERRY_PICK_HEAD", ec))
        return RepoState::CherryPicking;
    if (fs::exists(gitDir / "REVERT_HEAD", ec))
        return RepoState::Reverting;
    if (fs::exists(gitDir / "sequencer" / "todo", ec)) {
        // A multi-commit cherry-pick/revert stopped between commits.
        const std::string todo = readFileText(gitDir / "sequencer" / "todo");
        return todo.rfind("revert", 0) == 0 ? RepoState::Reverting : RepoState::CherryPicking;
    }
    // Per worktree, like the bisect's other files.
    if (fs::exists(gitDir / "BISECT_START", ec))
        return RepoState::Bisecting;
    return RepoState::None;
}

namespace {
bool reachableFromAnyTip(git_repository* repo, const git_oid& id, const std::vector<git_oid>& tips)
{
    for (const auto& t : tips)
        if (git_oid_equal(&t, &id))
            return true;
    if (tips.empty())
        return false;
    const bool r = git_graph_reachable_from_any(repo, &id, tips.data(), tips.size()) == 1;
    git_error_clear();
    return r;
}
} // namespace

int gAheadBehindMaxVisits = 20000;

namespace {
// Ahead/behind counts of `local` against `upstream`, capped at kCountCap + 1 (which means "more than kCountCap").
// A walk in time order from both tips, flags 1 = reached from local, 2 = from upstream. It ends when no queued
// commit is reached from one tip only and the rest of the queue is older than every counted commit, when both
// counts are over the cap, or after gAheadBehindMaxVisits commits. After the visit limit a side that may still
// grow shows as more than the cap: a partial count never shows as an exact number.
// shortcut: very skewed clocks (a parent newer than its child) can give a wrong count, upgrade if that matters.
void cappedAheadBehind(git_repository* repo, const git_oid& local, const git_oid& upstream, int& ahead, int& behind)
{
    struct State {
        unsigned flags = 0;
        bool queued = false;
        git_time_t time = 0;
    };
    struct Item {
        git_time_t time;
        git_oid id;
        bool operator<(const Item& o) const { return time < o.time; }
    };
    std::map<std::string, State> states;
    std::priority_queue<Item> queue;
    int a = 0, b = 0;
    int queuedWith[4] = {0, 0, 0, 0}; // queued commits by flags
    git_time_t oldestCounted = std::numeric_limits<git_time_t>::max(); // oldest commit reached from one tip only
    // The hex form: the bytes after the hash length are not always zero.
    auto key = [](const git_oid& id) { return toHex(id); };
    auto count = [&](unsigned flags, int d) {
        if (flags == 1)
            a += d;
        else if (flags == 2)
            b += d;
    };
    auto timeOf = [&](const git_oid& id, git_time_t& t) {
        git_commit* c = nullptr;
        if (git_commit_lookup(&c, repo, &id) != 0)
            return false;
        t = git_commit_time(c);
        git_commit_free(c);
        return true;
    };
    auto paint = [&](const git_oid& id, unsigned bits) {
        const std::string k = key(id);
        State& st = states[k];
        if ((st.flags | bits) == st.flags)
            return;
        // A commit that cannot be read is not counted.
        if (!st.queued && !timeOf(id, st.time)) {
            if (st.flags == 0)
                states.erase(k);
            return;
        }
        count(st.flags, -1);
        if (st.queued)
            --queuedWith[st.flags];
        st.flags |= bits;
        count(st.flags, 1);
        ++queuedWith[st.flags];
        if (!st.queued) {
            st.queued = true;
            queue.push({st.time, id});
        }
        if (st.flags != 3)
            oldestCounted = std::min(oldestCounted, st.time);
    };
    paint(local, 1);
    paint(upstream, 2);
    int visits = 0;
    bool cut = false;
    while (!queue.empty() && (a <= kCountCap || b <= kCountCap)) {
        // Equal times: a stale entry may still sit before a commit that is counted, so it is popped too.
        if (queuedWith[1] + queuedWith[2] == 0 && queue.top().time < oldestCounted)
            break;
        if (visits++ >= gAheadBehindMaxVisits) {
            cut = true;
            break;
        }
        const Item item = queue.top();
        queue.pop();
        State& st = states[key(item.id)];
        st.queued = false;
        --queuedWith[st.flags];
        const unsigned flags = st.flags;
        git_commit* c = nullptr;
        if (git_commit_lookup(&c, repo, &item.id) != 0)
            continue;
        for (unsigned i = 0, n = git_commit_parentcount(c); i < n; ++i)
            paint(*git_commit_parent_id(c, i), flags);
        git_commit_free(c);
    }
    git_error_clear();
    ahead = a > kCountCap || (cut && queuedWith[1] > 0) ? kCountCap + 1 : a;
    behind = b > kCountCap || (cut && queuedWith[2] > 0) ? kCountCap + 1 : b;
}
} // namespace

bool isPublished(git_repository* repo, const git_oid& id)
{
    std::vector<git_oid> tips;
    forEachReference(repo, [&](git_reference* ref) {
        const char* name = git_reference_name(ref);
        if (std::strncmp(name, "refs/remotes/", 13) == 0 && git_reference_type(ref) == GIT_REFERENCE_DIRECT)
            tips.push_back(*git_reference_target(ref));
        return true;
    });
    return reachableFromAnyTip(repo, id, tips);
}

DescendantsResult readDescendants(git_repository* repo, const Oid& commit, int maxVisits, const gg::CancelToken& cancel)
{
    gg::assertNotUiThread("readDescendants");
    const git_oid target = toGit(commit);
    git_commit* rawTarget = nullptr;
    if (git_commit_lookup(&rawTarget, repo, &target) != 0) {
        git_error_clear();
        return DescendantsResult::Unknown;
    }
    const std::int64_t targetTime = git_commit_time(Commit(rawTarget).get());
    git_revwalk* rawWalk = nullptr;
    if (git_revwalk_new(&rawWalk, repo) != 0) {
        git_error_clear();
        return DescendantsResult::Unknown;
    }
    Revwalk walk(rawWalk);
    // Time order from the tips, newest first, one commit at a time. No git_revwalk_hide: a hidden commit
    // makes libgit2 walk every commit that C does not reach before it returns the first one, which neither
    // the visit cap nor the cancel token can bound.
    git_revwalk_sorting(walk.get(), GIT_SORT_TIME);
    // A glob skips the refs that do not peel to a commit. The pushes fail when there are no such refs.
    for (const char* glob : {"refs/heads/*", "refs/remotes/*", "refs/tags/*"})
        if (git_revwalk_push_glob(walk.get(), glob) != 0)
            git_error_clear();
    if (git_revwalk_push_head(walk.get()) != 0)
        git_error_clear();
    int visits = 0;
    git_oid oid;
    for (;;) {
        gg::throwIfCancelled(cancel);
        if (visits >= maxVisits)
            return DescendantsResult::Unknown;
        if (git_revwalk_next(&oid, walk.get()) != 0)
            break;
        ++visits;
        git_commit* raw = nullptr;
        if (git_commit_lookup(&raw, repo, &oid) != 0) {
            git_error_clear();
            return DescendantsResult::Unknown;
        }
        Commit c(raw);
        for (unsigned i = 0, n = git_commit_parentcount(c.get()); i < n; ++i)
            if (git_oid_equal(git_commit_parent_id(c.get(), i), &target))
                return DescendantsResult::Found;
        // The walk goes newest first, so a child of C comes before the commits that are much older than C.
        // The margin is one day, as in git name-rev. A wrong "none" blocks a valid rebase, so it is wide.
        constexpr long long kMargin = 86400;
        if (git_commit_time(c.get()) < targetTime - kMargin)
            return DescendantsResult::None;
    }
    git_error_clear();
    return DescendantsResult::None;
}

// The main worktree first, then the linked ones. `worktreeId` is the id of the worktree that `repo` is
// ("main" for the main one): it sets isCurrent. An empty id marks none as current.
namespace {
fs::path mainWorktreePath(const fs::path& common, bool bare);
}
static std::vector<WorktreeInfo> readWorktrees(git_repository* repo, const fs::path& commonDir, const std::string& worktreeId)
{
    std::vector<WorktreeInfo> out;
    WorktreeInfo main;
    main.name = "main";
    main.isMain = true;
    const fs::path common = commonDir;
    const bool commonIsBare = [&] {
        Config cfg = repositoryConfig(repo);
        auto b = configBool(cfg.get(), "core.bare");
        return b.value_or(false);
    }();
    main.bare = commonIsBare;
    main.path = mainWorktreePath(common, commonIsBare);
    main.branch = headFileBranch(common / "HEAD", main.head);
    if (!main.branch.empty()) {
        git_oid oid;
        if (git_reference_name_to_id(&oid, repo, ("refs/heads/" + main.branch).c_str()) == 0)
            main.head = toOid(oid);
    }
    main.isCurrent = worktreeId == "main";
    out.push_back(main);

    StrArray names;
    git_worktree_list(&names.arr, repo); // on failure the list stays empty
    for (size_t i = 0; i < names.arr.count; ++i) {
        git_worktree* raw = nullptr;
        if (git_worktree_lookup(&raw, repo, names.arr.strings[i]) != 0)
            continue;
        Worktree wt(raw);
        WorktreeInfo info;
        info.name = names.arr.strings[i];
        info.path = fs::path(git_worktree_path(wt.get())).lexically_normal();
        Buf reason;
        info.locked = git_worktree_is_locked(&reason.buf, wt.get()) > 0;
        info.lockReason = gg::trim(reason.str());
        info.prunable = !info.locked && git_worktree_validate(wt.get()) != 0;
        git_error_clear();
        std::error_code ec;
        info.missing = !fs::exists(info.path, ec);
        info.branch = headFileBranch(common / "worktrees" / info.name / "HEAD", info.head);
        if (!info.branch.empty()) {
            git_oid oid;
            if (git_reference_name_to_id(&oid, repo, ("refs/heads/" + info.branch).c_str()) == 0)
                info.head = toOid(oid);
        }
        info.isCurrent = worktreeId == info.name;
        out.push_back(std::move(info));
    }
    // The directory order of libgit2 differs between file systems: sort the linked entries by name.
    std::sort(out.begin() + 1, out.end(), [](const WorktreeInfo& a, const WorktreeInfo& b) { return a.name < b.name; });
    return out;
}

SnapshotPtr readSnapshot(git_repository* repo, std::uint64_t generation, const gg::CancelToken& cancel)
{
    gg::assertNotUiThread("readSnapshot");
    auto snap = std::make_shared<Snapshot>();
    snap->generation = generation;
    snap->bare = git_repository_is_bare(repo) == 1;
    if (const char* wd = git_repository_workdir(repo))
        snap->workdir = fs::path(wd).lexically_normal();
    snap->gitDir = fs::path(git_repository_path(repo)).lexically_normal();
    snap->commonDir = fs::path(git_repository_commondir(repo)).lexically_normal();
    // libgit2's directories end with a separator: the name is the parent path's last part.
    auto leaf = [](const fs::path& p) { return p.parent_path().filename().string(); };
    snap->name = snap->bare ? leaf(snap->gitDir) : leaf(snap->workdir);
    snap->objectFormat = git_repository_oid_type(repo) == GIT_OID_SHA256 ? "sha256" : "sha1";
    if (git_repository_is_worktree(repo) == 1)
        snap->worktreeId = leaf(snap->gitDir);

    // HEAD
    snap->headUnborn = git_repository_head_unborn(repo) == 1;
    snap->headDetached = git_repository_head_detached(repo) == 1;
    {
        snap->headBranch = stripPrefix(headTarget(repo), "refs/heads/");
        git_oid oid;
        if (git_reference_name_to_id(&oid, repo, "HEAD") == 0) // fails when unborn
            snap->head = toOid(oid);
    }
    snap->state = detectState(repo, snap->stateDetail);
    // git commit takes MERGE_MSG whenever it exists (e.g. after cherry-pick --no-commit too).
    snap->mergeMessage = readFileText(snap->gitDir / "MERGE_MSG");
    {
        std::istringstream heads(readFileText(snap->gitDir / "MERGE_HEAD"));
        std::string line;
        while (std::getline(heads, line)) {
            const Oid id = Oid::fromHex(gg::trim(line));
            if (!id.isNull())
                snap->mergeHeads.push_back(id);
        }
    }
    if (snap->state != RepoState::None) {
        if (snap->state == RepoState::RebasingInteractive || snap->state == RepoState::Rebasing
            || snap->state == RepoState::Applying) {
            const fs::path dir = fs::exists(snap->gitDir / "rebase-merge") ? snap->gitDir / "rebase-merge"
                                                                           : snap->gitDir / "rebase-apply";
            snap->stateOnto = gg::trim(readFileText(dir / "head-name"));
            snap->stateOnto = stripPrefix(snap->stateOnto, "refs/heads/");
        }
        if (snap->state == RepoState::RebasingInteractive)
            snap->rebase = readRebaseProgress(repo, snap->gitDir / "rebase-merge");
    }

    // Worktrees (needed for branch → worktree mapping)
    snap->worktrees = readWorktrees(repo, snap->commonDir, snap->worktreeId);

    if (!snap->bare)
        snap->submodules = readSubmodules(repo, true);

    // References
    std::vector<std::pair<std::string, git_oid>> localBranches;
    // A remote HEAD is refs/remotes/<remote>/HEAD with a configured remote. Remote names may contain '/'.
    std::set<std::string> remoteNames;
    {
        StrArray names;
        git_remote_list(&names.arr, repo);
        for (size_t i = 0; i < names.arr.count; ++i)
            remoteNames.insert(names.arr.strings[i]);
    }
    forEachReference(repo, [&](git_reference* ref) {
        gg::throwIfCancelled(cancel);
        const std::string name = git_reference_name(ref);
        const bool remoteHeadName = name.rfind("refs/remotes/", 0) == 0 && name.size() > 18
            && name.compare(name.size() - 5, 5, "/HEAD") == 0
            && (remoteNames.count(name.substr(13, name.size() - 18)) > 0);
        if (remoteHeadName) {
            RemoteHeadInfo h;
            h.name = name.substr(13);
            h.remote = h.name.substr(0, h.name.size() - 5);
            git_oid oid;
            if (git_reference_type(ref) == GIT_REFERENCE_SYMBOLIC) {
                h.symref = stripPrefix(git_reference_symbolic_target(ref), "refs/remotes/");
                if (git_reference_name_to_id(&oid, repo, git_reference_symbolic_target(ref)) == 0)
                    h.target = toOid(oid);
                else
                    h.dangling = true;
                git_error_clear();
            } else {
                h.target = toOid(*git_reference_target(ref));
            }
            snap->remoteHeads.push_back(std::move(h));
            return true;
        }
        if (git_reference_type(ref) != GIT_REFERENCE_DIRECT)
            return true;
        const git_oid* target = git_reference_target(ref);
        if (name.rfind("refs/heads/", 0) == 0) {
            localBranches.emplace_back(name, *target);
        } else if (name.rfind("refs/remotes/", 0) == 0) {
            RemoteBranchInfo rb;
            rb.name = name.substr(13);
            rb.remote = rb.name.substr(0, rb.name.find('/'));
            rb.target = toOid(*target);
            snap->remoteBranches.push_back(std::move(rb));
        } else if (name.rfind("refs/tags/", 0) == 0) {
            TagInfo tag;
            tag.name = name.substr(10);
            // A lightweight tag needs only its type: the odb header read skips the parse of the commit.
            git_odb* odb = nullptr;
            size_t headerSize = 0;
            git_object_t type = GIT_OBJECT_INVALID;
            const bool lightweight = git_repository_odb(&odb, repo) == 0 && git_odb_read_header(&headerSize, &type, odb, target) == 0
                && type != GIT_OBJECT_TAG;
            if (odb)
                git_odb_free(odb);
            git_error_clear();
            git_object* obj = nullptr;
            if (lightweight) {
                tag.target = toOid(*target);
            } else if (git_object_lookup(&obj, repo, target, GIT_OBJECT_ANY) == 0) {
                Object o(obj);
                if (git_object_type(o.get()) == GIT_OBJECT_TAG) {
                    tag.annotated = true;
                    tag.object = toOid(*target);
                    const char* msg = git_tag_message(reinterpret_cast<git_tag*>(o.get()));
                    tag.message = msg ? msg : "";
                    git_object* peeled = nullptr;
                    if (git_object_peel(&peeled, o.get(), GIT_OBJECT_COMMIT) == 0) {
                        tag.target = toOid(*git_object_id(peeled));
                        git_object_free(peeled);
                    } else {
                        tag.target = toOid(*git_tag_target_id(reinterpret_cast<git_tag*>(o.get())));
                    }
                } else {
                    tag.target = toOid(*target);
                }
            } else {
                tag.target = toOid(*target);
            }
            snap->tags.push_back(std::move(tag));
        }
        return true;
    });

    for (const std::string& id : gg::keep::read(repo)) {
        gg::throwIfCancelled(cancel);
        KeptInfo k;
        k.id = Oid::fromHex(id);
        const git_oid oid = toGit(k.id);
        git_commit* commit = nullptr;
        if (k.id.isNull() || git_commit_lookup(&commit, repo, &oid) != 0) {
            git_error_clear();
            continue;
        }
        const char* summary = git_commit_summary(commit);
        k.summary = summary ? summary : "";
        git_commit_free(commit);
        snap->kept.push_back(std::move(k));
    }

    for (const auto& [full, oid] : localBranches) {
        gg::throwIfCancelled(cancel);
        BranchInfo b;
        b.name = full.substr(11);
        b.target = toOid(oid);
        b.isHead = !snap->headDetached && b.name == snap->headBranch && !snap->bare;
        for (const auto& wt : snap->worktrees)
            if (!wt.isCurrent && wt.branch == b.name)
                b.worktree = wt.name;
        Buf up;
        if (git_branch_upstream_name(&up.buf, repo, full.c_str()) == 0) {
            const std::string upRef = up.str();
            b.upstream = stripPrefix(upRef, "refs/remotes/");
            b.upstreamLocal = upRef.rfind("refs/heads/", 0) == 0;
            git_oid upOid;
            if (git_reference_name_to_id(&upOid, repo, upRef.c_str()) == 0) {
                cappedAheadBehind(repo, oid, upOid, b.ahead, b.behind);
            } else {
                b.upstreamGone = true;
            }
        } else {
            git_error_clear();
        }
        snap->branches.push_back(std::move(b));
    }
    // An unborn current branch is still shown as the current branch label (not as a ref).
    auto byName = [](const auto& a, const auto& b) { return a.name < b.name; };
    std::sort(snap->branches.begin(), snap->branches.end(), byName);
    std::sort(snap->remoteBranches.begin(), snap->remoteBranches.end(), byName);
    std::sort(snap->remoteHeads.begin(), snap->remoteHeads.end(), byName);
    std::sort(snap->tags.begin(), snap->tags.end(), byName);

    // Remotes
    {
        StrArray names;
        git_remote_list(&names.arr, repo); // on failure the list stays empty
        Config cfg = repositoryConfig(repo);
        for (size_t i = 0; i < names.arr.count; ++i) {
            git_remote* raw = nullptr;
            if (git_remote_lookup(&raw, repo, names.arr.strings[i]) != 0)
                continue;
            Remote r(raw);
            RemoteInfo info;
            info.name = names.arr.strings[i];
            info.url = git_remote_url(r.get()) ? git_remote_url(r.get()) : "";
            info.pushUrl = git_remote_pushurl(r.get()) ? git_remote_pushurl(r.get()) : "";
            info.pruneOnFetch = configBool(cfg.get(), ("remote." + info.name + ".prune").c_str()).value_or(false);
            snap->remotes.push_back(std::move(info));
        }
        for (BranchInfo& b : snap->branches) {
            for (const RemoteInfo& r : snap->remotes) {
                if (b.upstream.size() > r.name.size() && b.upstream.compare(0, r.name.size(), r.name) == 0
                    && b.upstream[r.name.size()] == '/' && r.name.size() > b.upstreamRemote.size())
                    b.upstreamRemote = r.name;
            }
            if (b.upstreamRemote.empty() && !b.upstream.empty() && !b.upstreamLocal)
                b.upstreamRemote = b.upstream.substr(0, b.upstream.find('/'));
        }
        // A remote name may contain '/': the longest configured remote that prefixes the ref wins.
        for (RemoteBranchInfo& rb : snap->remoteBranches) {
            for (const RemoteInfo& r : snap->remotes) {
                if (r.name.size() > rb.remote.size() && rb.name.size() > r.name.size()
                    && rb.name.compare(0, r.name.size(), r.name) == 0 && rb.name[r.name.size()] == '/')
                    rb.remote = r.name;
            }
        }
    }

    // Stashes
    {
        struct Ctx {
            git_repository* repo;
            std::vector<StashInfo>* out;
        } ctx{repo, &snap->stashes};
        git_stash_foreach(
            repo,
            [](size_t index, const char* message, const git_oid* id, void* payload) -> int {
                auto* c = static_cast<Ctx*>(payload);
                StashInfo s;
                s.index = static_cast<int>(index);
                s.message = message ? message : "";
                s.commit = toOid(*id);
                git_commit* raw = nullptr;
                if (git_commit_lookup(&raw, c->repo, id) == 0) {
                    Commit commit(raw);
                    s.time = git_commit_time(commit.get());
                    if (git_commit_parentcount(commit.get()) > 1)
                        s.indexCommit = toOid(*git_commit_parent_id(commit.get(), 1));
                    if (git_commit_parentcount(commit.get()) > 0)
                        s.base = toOid(*git_commit_parent_id(commit.get(), 0));
                    s.hasUntracked = git_commit_parentcount(commit.get()) > 2;
                    if (git_commit_parentcount(commit.get()) > 1) {
                        git_commit* base = nullptr;
                        git_commit* indexCommit = nullptr;
                        if (git_commit_parent(&base, commit.get(), 0) == 0 && git_commit_parent(&indexCommit, commit.get(), 1) == 0)
                            s.hasIndexChanges = !git_oid_equal(git_commit_tree_id(base), git_commit_tree_id(indexCommit));
                        git_commit_free(base);
                        git_commit_free(indexCommit);
                    }
                }
                c->out->push_back(std::move(s));
                return 0;
            },
            &ctx);
        git_error_clear();
    }
    return snap;
}

// ---- Status ------------------------------------------------------------------------------------

namespace {

ChangeKind kindFromDelta(git_delta_t s)
{
    switch (s) {
    case GIT_DELTA_ADDED: return ChangeKind::Added;
    case GIT_DELTA_DELETED: return ChangeKind::Deleted;
    case GIT_DELTA_RENAMED: return ChangeKind::Renamed;
    case GIT_DELTA_COPIED: return ChangeKind::Copied;
    case GIT_DELTA_TYPECHANGE: return ChangeKind::TypeChanged;
    case GIT_DELTA_UNTRACKED: return ChangeKind::Untracked;
    case GIT_DELTA_CONFLICTED: return ChangeKind::Conflicted;
    default: return ChangeKind::Modified;
    }
}

StatusEntry entryFromDelta(const git_diff_delta* d)
{
    StatusEntry e;
    e.kind = kindFromDelta(d->status);
    e.path = d->new_file.path;
    if (d->status == GIT_DELTA_DELETED)
        e.path = d->old_file.path;
    if (d->status == GIT_DELTA_RENAMED || d->status == GIT_DELTA_COPIED)
        e.oldPath = d->old_file.path;
    e.binary = (d->flags & GIT_DIFF_FLAG_BINARY) != 0;
    e.submodule = d->old_file.mode == GIT_FILEMODE_COMMIT || d->new_file.mode == GIT_FILEMODE_COMMIT;
    return e;
}

} // namespace

namespace {

StatusPtr readStatusOnce(git_repository* repo, std::uint64_t generation, const gg::CancelToken& cancel,
    const std::function<void(StatusPtr)>& partial)
{
    auto result = std::make_shared<StatusResult>();
    result->generation = generation;
    if (git_repository_is_bare(repo) == 1)
        return result;

    git_index* rawIndex = nullptr;
    check(git_repository_index(&rawIndex, repo), "git_repository_index");
    Index index(rawIndex);
    git_index_read(index.get(), 0);

    // Conflicts (index stages 1–3)
    std::set<std::string> conflicted;
    if (git_index_has_conflicts(index.get())) {
        git_index_conflict_iterator* rawIt = nullptr;
        if (git_index_conflict_iterator_new(&rawIt, index.get()) == 0) {
            const git_index_entry *anc = nullptr, *ours = nullptr, *theirs = nullptr;
            while (git_index_conflict_next(&anc, &ours, &theirs, rawIt) == 0) {
                StatusEntry e;
                e.kind = ChangeKind::Conflicted;
                e.path = ours ? ours->path : theirs ? theirs->path : anc->path;
                e.stage1 = anc != nullptr;
                e.stage2 = ours != nullptr;
                e.stage3 = theirs != nullptr;
                e.conflictDescription = conflictDescription(e.stage1, e.stage2, e.stage3);
                // Binary if any side is (git's heuristic on the blob): no text regions possible.
                for (const git_index_entry* side : {anc, ours, theirs}) {
                    git_blob* blob = nullptr;
                    if (side && git_blob_lookup(&blob, repo, &side->id) == 0) {
                        e.binary = e.binary || git_blob_is_binary(blob);
                        git_blob_free(blob);
                    } else {
                        git_error_clear();
                    }
                }
                conflicted.insert(e.path);
                result->conflicted.push_back(std::move(e));
            }
            git_index_conflict_iterator_free(rawIt);
        }
    }

    // Intent-to-add entries
    std::set<std::string> ita;
    const size_t n = git_index_entrycount(index.get());
    for (size_t i = 0; i < n; ++i) {
        const git_index_entry* e = git_index_get_byindex(index.get(), i);
        if (e->flags_extended & GIT_INDEX_ENTRY_INTENT_TO_ADD)
            ita.insert(e->path);
    }

    // Staged: HEAD tree → index
    {
        Tree headTree;
        git_oid headId;
        if (git_reference_name_to_id(&headId, repo, "HEAD") == 0) {
            Commit c = lookupCommit(repo, headId);
            headTree = commitTree(c.get());
        }
        git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
        opts.flags = GIT_DIFF_INCLUDE_TYPECHANGE;
        git_diff* raw = nullptr;
        check(git_diff_tree_to_index(&raw, repo, headTree.get(), index.get(), &opts), "git_diff_tree_to_index");
        Diff diff(raw);
        git_diff_find_options fo = GIT_DIFF_FIND_OPTIONS_INIT;
        fo.flags = GIT_DIFF_FIND_RENAMES;
        git_diff_find_similar(diff.get(), &fo);
        const size_t count = git_diff_num_deltas(diff.get());
        for (size_t i = 0; i < count; ++i) {
            const git_diff_delta* d = git_diff_get_delta(diff.get(), i);
            StatusEntry e = entryFromDelta(d);
            if (conflicted.count(e.path) || ita.count(e.path) || d->status == GIT_DELTA_CONFLICTED)
                continue;
            result->staged.push_back(std::move(e));
        }
    }

    // Unstaged + untracked: index → working tree, published in pieces on big worktrees.
    {
        struct Ctx {
            StatusResult* result;
            const std::set<std::string>* conflicted;
            const std::set<std::string>* ita;
            const gg::CancelToken* cancel;
            const std::function<void(StatusPtr)>* partial;
            std::chrono::steady_clock::time_point start, lastPublish;
            bool published = false;
        } ctx{result.get(), &conflicted, &ita, &cancel, &partial, std::chrono::steady_clock::now(), {}, false};
        ctx.lastPublish = ctx.start;

        git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
        opts.flags = GIT_DIFF_INCLUDE_UNTRACKED | GIT_DIFF_RECURSE_UNTRACKED_DIRS | GIT_DIFF_INCLUDE_TYPECHANGE
            | GIT_DIFF_UPDATE_INDEX;
        opts.flags &= ~static_cast<unsigned>(GIT_DIFF_UPDATE_INDEX); // never write the index from a reader
        opts.payload = &ctx;
        opts.notify_cb = [](const git_diff* /*sofar*/, const git_diff_delta* d, const char*, void* payload) -> int {
            auto* c = static_cast<Ctx*>(payload);
            if (c->cancel->cancelled())
                return GIT_EUSER;
            StatusEntry e = entryFromDelta(d);
            if (c->conflicted->count(e.path) || d->status == GIT_DELTA_CONFLICTED)
                return 1; // skip: shown under Conflicted
            if (d->status == GIT_DELTA_UNTRACKED) {
                e.kind = ChangeKind::Untracked;
                c->result->untracked.push_back(std::move(e));
            } else {
                if (c->ita->count(e.path)) {
                    e.intentToAdd = true;
                    e.kind = ChangeKind::Added;
                }
                c->result->unstaged.push_back(std::move(e));
            }
            // Publish partial results ("scanning…") once many changes have arrived, and then
            // periodically, so huge worktrees show progress instead of waiting for the full scan.
            // Each partial result copies the whole result: after the first one, at most one in a second.
            const auto now = std::chrono::steady_clock::now();
            const size_t seen = c->result->unstaged.size() + c->result->untracked.size();
            const bool firstBatch = !c->published && seen >= 256;
            const bool periodic = now - c->start > std::chrono::milliseconds(150)
                && now - c->lastPublish > std::chrono::milliseconds(c->published ? 1000 : 250);
            if (*c->partial && (firstBatch || periodic)) {
                auto snapshot = std::make_shared<StatusResult>(*c->result);
                snapshot->partial = true;
                (*c->partial)(snapshot);
                c->lastPublish = now;
                c->published = true;
            }
            return 1; // we collected it ourselves; libgit2 need not keep it
        };
        opts.progress_cb = [](const git_diff*, const char*, const char*, void* payload) -> int {
            return static_cast<Ctx*>(payload)->cancel->cancelled() ? GIT_EUSER : 0;
        };
        git_diff* raw = nullptr;
        const int rc = git_diff_index_to_workdir(&raw, repo, index.get(), &opts);
        Diff diff(raw);
        if (cancel.cancelled())
            throw gg::Cancelled{};
        check(rc, "git_diff_index_to_workdir");
        // What changed inside each submodule: new commits, modified content, untracked content.
        for (auto& e : result->unstaged) {
            if (!e.submodule)
                continue;
            git_submodule* rawSub = nullptr;
            if (git_submodule_lookup(&rawSub, repo, e.path.c_str()) != 0) {
                git_error_clear();
                continue;
            }
            unsigned flags = 0;
            if (git_submodule_status(&flags, repo, git_submodule_name(rawSub), GIT_SUBMODULE_IGNORE_UNSPECIFIED) == 0) {
                if (flags & GIT_SUBMODULE_STATUS_WD_MODIFIED)
                    e.submoduleState |= NewCommits;
                if (flags & (GIT_SUBMODULE_STATUS_WD_INDEX_MODIFIED | GIT_SUBMODULE_STATUS_WD_WD_MODIFIED))
                    e.submoduleState |= ModifiedContent;
                if (flags & GIT_SUBMODULE_STATUS_WD_UNTRACKED)
                    e.submoduleState |= UntrackedContent;
                if (flags & GIT_SUBMODULE_STATUS_WD_DELETED)
                    e.submoduleState |= Missing;
            } else {
                git_error_clear();
            }
            git_submodule_free(rawSub);
        }
        // Intent-to-add files that libgit2 does not report as modified are still "added".
        std::unordered_set<std::string> unstagedPaths;
        for (const StatusEntry& e : result->unstaged)
            unstagedPaths.insert(e.path);
        for (const auto& path : ita) {
            if (!unstagedPaths.count(path)) {
                StatusEntry e;
                e.path = path;
                e.kind = ChangeKind::Added;
                e.intentToAdd = true;
                result->unstaged.push_back(std::move(e));
            }
        }
    }
    auto byPath = [](const StatusEntry& a, const StatusEntry& b) { return a.path < b.path; };
    std::sort(result->staged.begin(), result->staged.end(), byPath);
    std::sort(result->unstaged.begin(), result->unstaged.end(), byPath);
    std::sort(result->untracked.begin(), result->untracked.end(), byPath);
    std::sort(result->conflicted.begin(), result->conflicted.end(), byPath);
    return result;
}

// The libgit2 scan. Retries when a file changes while it is hashed.
StatusPtr readStatusLibgit2(git_repository* repo, std::uint64_t generation, const gg::CancelToken& cancel,
    const std::function<void(StatusPtr)>& partial)
{
    // A file replaced or removed while it is hashed (another writer: a checkout, an undo, an
    // editor saving) fails the scan with an OS error; the next scan sees the new state.
    for (int attempt = 0;; ++attempt) {
        try {
            return readStatusOnce(repo, generation, cancel, partial);
        } catch (const gg::git2::Error& e) {
            if (e.klass() != GIT_ERROR_OS || attempt >= 2 || cancel.cancelled())
                throw;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

// True when git stderr says git refuses the repository because another user owns it.
bool isDubiousOwnership(const std::string& err)
{
    return err.find("dubious ownership") != std::string::npos;
}

// Logs the ownership warning once for each repository path in the process.
void warnDubiousOwnershipOnce(const std::string& path)
{
    static std::mutex mutex;
    static std::set<std::string> seen;
    {
        std::lock_guard lock(mutex);
        if (!seen.insert(path).second)
            return;
    }
    spdlog::warn("git status: git refuses {} (dubious ownership), using libgit2", path);
}

// `git status --porcelain=v2 -z`. Falls back to libgit2 when git does not start
// or refuses the repository because of its owner.
StatusPtr readStatusGit(git_repository* repo, std::uint64_t generation, const gg::CancelToken& cancel,
    const std::function<void(StatusPtr)>& partial)
{
    if (git_repository_is_bare(repo) == 1) {
        auto empty = std::make_shared<StatusResult>();
        empty->generation = generation;
        return empty;
    }
    const auto start = std::chrono::steady_clock::now();
    // --no-optional-locks: git takes no index.lock and does not write the index. No lock stays
    // behind, so it is safe to kill this process. It must come right after `git`.
    gg::RunRequest r;
    r.args = {"git", "--no-optional-locks", "status", "--porcelain=v2", "-z", "--untracked-files=all", "--renames"};
    if (const char* workdir = git_repository_workdir(repo))
        r.cwd = workdir;
    r.cancel = cancel;
    gg::RunResult res = gg::run(r);
    if (res.startFailed) {
        spdlog::warn("git status: cannot start git ({}), using libgit2", res.err);
        return readStatusLibgit2(repo, generation, cancel, partial);
    }
    if (res.cancelled || cancel.cancelled())
        throw gg::Cancelled{};
    if (res.exitCode != 0 && isDubiousOwnership(res.err)) {
        // libgit2 owner validation is off on purpose (Git2.cpp), so such a repository stays
        // readable. The git CLI refuses it for good: a retry cannot help.
        warnDubiousOwnershipOnce(git_repository_workdir(repo) ? git_repository_workdir(repo) : "");
        return readStatusLibgit2(repo, generation, cancel, partial);
    }
    if (res.exitCode != 0) {
        // A file changed while git scanned: the next scan sees the new state.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        res = gg::run(r);
        if (res.cancelled || cancel.cancelled())
            throw gg::Cancelled{};
        if (res.exitCode != 0)
            throw std::runtime_error("git status: " + res.message());
    }

    ParsedStatus parsed = parsePorcelainV2(res.out);
    auto result = std::make_shared<StatusResult>(std::move(parsed.status));
    result->generation = generation;
    result->partial = false;

    // Binary if any side of a conflict is (git's heuristic on the blob): no text regions possible.
    for (size_t i = 0; i < result->conflicted.size() && i < parsed.conflictOids.size(); ++i) {
        StatusEntry& e = result->conflicted[i];
        const auto& oids = parsed.conflictOids[i];
        for (const std::string* hex : {&oids.h1, &oids.h2, &oids.h3}) {
            git_oid id;
            git_blob* blob = nullptr;
            const git_oid_t type = hex->size() == GIT_OID_SHA256_HEXSIZE ? GIT_OID_SHA256 : GIT_OID_SHA1;
            if (git_oid_fromstr(&id, hex->c_str(), type) != 0 || git_oid_is_zero(&id)) {
                git_error_clear();
                continue;
            }
            if (git_blob_lookup(&blob, repo, &id) == 0) {
                e.binary = e.binary || git_blob_is_binary(blob);
                git_blob_free(blob);
            } else {
                git_error_clear();
            }
        }
    }
    spdlog::debug("git status: {} ms, {} staged, {} unstaged, {} untracked, {} conflicted",
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count(),
        result->staged.size(), result->unstaged.size(), result->untracked.size(), result->conflicted.size());
    return result;
}

} // namespace

StatusPtr readStatus(git_repository* repo, std::uint64_t generation, const gg::CancelToken& cancel,
    const std::function<void(StatusPtr)>& partial, StatusBackend backend)
{
    gg::assertNotUiThread("readStatus");
    if (backend == StatusBackend::Libgit2)
        return readStatusLibgit2(repo, generation, cancel, partial);
    return readStatusGit(repo, generation, cancel, partial);
}

// HEAD's blob content at `path` ("" when the path does not exist there or is not a blob).
std::string headBlobText(git_repository* repo, const git_tree* headTree, const std::string& path)
{
    if (!headTree)
        return {};
    git_tree_entry* raw = nullptr;
    if (git_tree_entry_bypath(&raw, headTree, path.c_str()) != 0) {
        git_error_clear();
        return {};
    }
    TreeEntry entry(raw);
    if (git_tree_entry_type(entry.get()) != GIT_OBJECT_BLOB)
        return {};
    git_blob* rawBlobPtr = nullptr;
    if (git_blob_lookup(&rawBlobPtr, repo, git_tree_entry_id(entry.get())) != 0) {
        git_error_clear();
        return {};
    }
    Blob blob(rawBlobPtr);
    const auto* data = static_cast<const char*>(git_blob_rawcontent(blob.get()));
    return std::string(data, static_cast<size_t>(git_blob_rawsize(blob.get())));
}

void addFirstClassConflicts(git_repository* repo, StatusResult& status, void* conflictCache)
{
    if (git_repository_is_bare(repo) == 1)
        return;
    auto& cache = *static_cast<gg::conflicts::Cache*>(conflictCache);
    const fs::path workdir = git_repository_workdir(repo);
    std::set<std::string> native;
    for (const auto& e : status.conflicted)
        native.insert(e.path);
    // Changed paths with how the status lists them (a bit per list and the entry kind of each list),
    // which keys the file scan cache.
    std::map<std::string, unsigned> changed;
    {
        unsigned shift = 0;
        for (const auto* list : {&status.staged, &status.unstaged, &status.untracked}) {
            for (const auto& e : *list)
                changed[e.path] |= (1u << shift) | (static_cast<unsigned>(e.kind) << (8 * (shift + 1)));
            ++shift;
        }
    }
    std::map<std::string, int> found;
    std::set<std::string> headConflicted; // paths whose HEAD blob holds a first-class conflict
    git_oid head;
    Tree headTree;
    if (git_reference_name_to_id(&head, repo, "HEAD") == 0) {
        Commit headCommit = lookupCommit(repo, head);
        headTree = commitTree(headCommit.get());
        for (const auto& f : gg::conflicts::commitConflicts(repo, head, cache)) {
            headConflicted.insert(f.path);
            // A path with index stages has its entry already: a second one gives two rows with one ID.
            if (!changed.count(f.path) && !native.count(f.path))
                found[f.path] = f.sides;
        }
    }
    git_error_clear();
    // Edited files: their content on disk decides. A file whose HEAD version was conflicted but
    // whose edit is no longer conflicted may have broken the region instead of resolving it
    // (deleted a "=======" / "|||||||" line, leaving "<<<<<<<"/">>>>>>>" behind as plain text):
    // record that on its ordinary Modified entry so Changes and the commit warning can warn about it.
    std::map<std::string, std::vector<size_t>> broken;
    // Without gg.firstClassConflicts no path is eligible and HEAD has no conflicted path, so no
    // content can matter.
    std::set<std::string> kept; // paths with a valid cache entry
    if (gg::conflicts::enabled(repo)) {
        // A file is read only when its size or mtime changed (or the status lists it differently).
        // A file changed close to the moment it was read may change again without a new mtime:
        // it is read once more on a later refresh.
        const auto now = fs::file_time_type::clock::now();
        const std::string headKey = headConflicted.empty() ? std::string() : toHex(head);
        for (const auto& [path, kind] : changed) {
            if (native.count(path))
                continue;
            std::error_code ec;
            const fs::path p = workdir / path;
            if (!fs::is_regular_file(p, ec))
                continue;
            const std::uintmax_t size = fs::file_size(p, ec);
            const auto mtime = fs::last_write_time(p, ec);
            if (ec || size > kMaxTextBytes)
                continue;
            const std::string needHeadKey = headConflicted.count(path) ? headKey : std::string();
            kept.insert(path);
            auto& scan = cache.fileScans[path];
            const bool fresh = scan.size == size && scan.mtime == mtime && scan.kind == kind
                && scan.scannedAt != fs::file_time_type{} && scan.mtime + kRacyWindow <= scan.scannedAt;
            if (!fresh || scan.headKey != needHeadKey) {
                const std::string content = readFileText(p);
                ++cache.fileReads;
                scan = gg::conflicts::FileScan{size, mtime, now, kind, gg::conflicts::contentSides(content), needHeadKey, {}};
                if (!needHeadKey.empty())
                    scan.broken = gg::markers::brokenMarkers(headBlobText(repo, headTree.get(), path), content);
            }
            if (scan.sides > 0 && gg::conflicts::eligible(repo, nullptr, path))
                found[path] = scan.sides;
            else if (!scan.broken.empty())
                broken[path] = scan.broken;
        }
    }
    // Forget the paths that left the status (or became unreadable or too large).
    std::erase_if(cache.fileScans, [&](const auto& kv) { return !kept.count(kv.first); });
    for (const auto& [path, sides] : found) {
        StatusEntry e;
        e.path = path;
        e.kind = ChangeKind::Conflicted;
        e.firstClass = true;
        e.sides = sides;
        e.conflictDescription = std::to_string(sides) + "-sided conflict";
        status.conflicted.push_back(std::move(e));
    }
    std::sort(status.conflicted.begin(), status.conflicted.end(),
        [](const StatusEntry& a, const StatusEntry& b) { return a.path < b.path; });
    if (!broken.empty())
        for (auto* list : {&status.staged, &status.unstaged})
            for (auto& e : *list)
                if (auto it = broken.find(e.path); it != broken.end())
                    e.brokenMarkerLines = it->second;
    status.headConflicts.assign(headConflicted.begin(), headConflicted.end());
}

// ---- Diff --------------------------------------------------------------------------------------

namespace {

constexpr size_t kMaxDiffLines = 20000;
// The bytes of one diff line that are kept. The editor cannot lay out a longer line (a minified file).
constexpr size_t kMaxDiffLineBytes = 20000;
// The lines of all files of one diff: 10 files at the per-file cap. Later files are `truncated`.
constexpr size_t kMaxDiffTotalLines = 10 * kMaxDiffLines;

bool isImagePath(const std::string& p)
{
    std::string ext = fs::path(p).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const std::set<std::string> kImages{".png", ".jpg", ".jpeg", ".gif", ".bmp", ".webp", ".ico"};
    return kImages.count(ext) > 0;
}

// "WxH" from PNG, GIF, BMP or JPEG header bytes ("" when unknown).
std::string imageDims(std::string_view b)
{
    auto be16 = [&](size_t i) { return (static_cast<unsigned char>(b[i]) << 8) | static_cast<unsigned char>(b[i + 1]); };
    auto le16 = [&](size_t i) { return static_cast<unsigned char>(b[i]) | (static_cast<unsigned char>(b[i + 1]) << 8); };
    auto be32 = [&](size_t i) { return (static_cast<std::uint32_t>(be16(i)) << 16) | static_cast<std::uint32_t>(be16(i + 2)); };
    auto le32 = [&](size_t i) { return static_cast<std::uint32_t>(le16(i)) | (static_cast<std::uint32_t>(le16(i + 2)) << 16); };
    auto dims = [](long long w, long long h) { return std::to_string(w) + "x" + std::to_string(h); };
    if (b.size() >= 24 && b.compare(1, 3, "PNG") == 0)
        return dims(be32(16), be32(20));
    if (b.size() >= 10 && b.compare(0, 3, "GIF") == 0)
        return dims(le16(6), le16(8));
    if (b.size() >= 26 && b.compare(0, 2, "BM") == 0)
        return dims(le32(18), std::labs(static_cast<int>(le32(22))));
    if (b.size() >= 4 && static_cast<unsigned char>(b[0]) == 0xFF && static_cast<unsigned char>(b[1]) == 0xD8) {
        size_t i = 2;
        while (i + 9 < b.size()) {
            if (static_cast<unsigned char>(b[i]) != 0xFF) {
                ++i;
                continue;
            }
            const unsigned char marker = static_cast<unsigned char>(b[i + 1]);
            if (marker >= 0xC0 && marker <= 0xC3)
                return dims(be16(i + 7), be16(i + 5));
            i += 2 + static_cast<size_t>(be16(i + 2));
        }
    }
    return {};
}

// The parser needs the header, or the JPEG segments up to the first SOF marker: a prefix is enough.
constexpr size_t kImagePrefixBytes = 1024 * 1024;

// The dimensions of the image in a blob. libgit2 gives a pointer to the content: no copy is made.
std::string blobImageDims(git_repository* repo, const git_oid& id)
{
    if (git_oid_is_zero(&id))
        return {};
    git_blob* raw = nullptr;
    if (git_blob_lookup(&raw, repo, &id) != 0) {
        git_error_clear();
        return {};
    }
    Blob b(raw);
    const size_t n = std::min<size_t>(static_cast<size_t>(git_blob_rawsize(b.get())), kImagePrefixBytes);
    gImageBytesRead += n;
    return imageDims({static_cast<const char*>(git_blob_rawcontent(b.get())), n});
}

// The dimensions of the image in a file: only the prefix is read.
std::string fileImageDims(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    std::string prefix(kImagePrefixBytes, '\0');
    in.read(prefix.data(), static_cast<std::streamsize>(prefix.size()));
    prefix.resize(static_cast<size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    gImageBytesRead += prefix.size();
    return imageDims(prefix);
}

std::shared_ptr<std::vector<std::string>> splitText(const std::string& s)
{
    auto lines = std::make_shared<std::vector<std::string>>();
    size_t start = 0;
    while (start < s.size()) {
        size_t end = s.find('\n', start);
        if (end == std::string::npos) {
            lines->push_back(s.substr(start));
            break;
        }
        size_t e = end;
        if (e > start && s[e - 1] == '\r')
            --e;
        lines->push_back(s.substr(start, e - start));
        start = end + 1;
    }
    return lines;
}

// The text of a working tree file in its stored form: the clean filters of the path (core.autocrlf, the eol and
// text attributes, a filter driver) turn CRLF into LF. A diff or a blame against a blob needs this form. On a
// failure or without a filter the text stays as it is.
std::string toStoredForm(git_repository* repo, const std::string& path, std::string text)
{
    git_filter_list* rawFilters = nullptr;
    if (git_filter_list_load(&rawFilters, repo, nullptr, path.c_str(), GIT_FILTER_TO_ODB, GIT_FILTER_DEFAULT) == 0
        && rawFilters) {
        Handle<git_filter_list, git_filter_list_free> filters(rawFilters);
        Buf stored;
        if (git_filter_list_apply_to_buffer(&stored.buf, filters.get(), text.data(), text.size()) == 0)
            return stored.str();
        git_error_clear();
    } else {
        git_error_clear();
    }
    return text;
}

Tree treeOf(git_repository* repo, const Oid& commitId)
{
    if (commitId.isNull())
        return Tree();
    const git_oid oid = toGit(commitId);
    Commit c = lookupCommit(repo, oid);
    return commitTree(c.get());
}

Tree parentTree(git_repository* repo, const Oid& commitId, unsigned n)
{
    const git_oid oid = toGit(commitId);
    Commit c = lookupCommit(repo, oid);
    if (git_commit_parentcount(c.get()) <= n)
        return Tree();
    git_commit* raw = nullptr;
    check(git_commit_parent(&raw, c.get(), n), "git_commit_parent");
    Commit p(raw);
    return commitTree(p.get());
}

// The text of a blob; nullopt when it is over the size limit, binary or unreadable. A zero id is an empty text.
std::optional<std::string> blobText(git_repository* repo, const git_oid& id)
{
    if (git_oid_is_zero(&id))
        return std::string();
    git_blob* raw = nullptr;
    if (git_blob_lookup(&raw, repo, &id) != 0)
        return std::nullopt;
    Blob b(raw);
    if (static_cast<std::uint64_t>(git_blob_rawsize(b.get())) > kMaxTextBytes || git_blob_is_binary(b.get()))
        return std::nullopt;
    return blobContent(b.get());
}

} // namespace

namespace {

// The hunks of `patch` into `f`: at most kMaxDiffLines lines (then `truncated`) unless `full`.
// A line over kMaxDiffLineBytes is cut and gets a marker. Then `linesCut` is set, also if `full`,
// so no staging patch uses the cut text.
// `budget` (if set) is the shared line count left for the diff: it also limits the lines, and it shrinks.
// (Binary patches have no hunks.)
void readHunks(git_patch* patch, DiffFile& f, bool full, size_t* budget = nullptr)
{
    size_t total = 0;
    const size_t limit = budget ? std::min(kMaxDiffLines, *budget) : kMaxDiffLines;
    const size_t hunks = git_patch_num_hunks(patch);
    for (size_t h = 0; h < hunks && !f.truncated; ++h) {
        const git_diff_hunk* gh = nullptr;
        size_t lines = 0;
        git_patch_get_hunk(&gh, &lines, patch, h);
        DiffHunk hunk;
        hunk.header = std::string(gh->header, gh->header_len);
        while (!hunk.header.empty() && (hunk.header.back() == '\n' || hunk.header.back() == '\r'))
            hunk.header.pop_back();
        hunk.oldStart = gh->old_start;
        hunk.oldLines = gh->old_lines;
        hunk.newStart = gh->new_start;
        hunk.newLines = gh->new_lines;
        for (size_t l = 0; l < lines; ++l) {
            const git_diff_line* gl = nullptr;
            git_patch_get_line_in_hunk(&gl, patch, h, l);
            if (gl->origin == GIT_DIFF_LINE_CONTEXT_EOFNL || gl->origin == GIT_DIFF_LINE_ADD_EOFNL
                || gl->origin == GIT_DIFF_LINE_DEL_EOFNL) {
                hunk.lines.back().noNewline = true; // always after the line it is about
                continue;
            }
            if (!full && total >= limit) {
                f.truncated = true;
                break;
            }
            DiffLine line;
            line.origin = gl->origin;
            line.oldNo = gl->old_lineno;
            line.newNo = gl->new_lineno;
            line.text.assign(gl->content, gl->content_len); // never empty: a line or its "\n"
            if (line.text.back() == '\n') {
                line.text.pop_back();
                if (!line.text.empty() && line.text.back() == '\r') {
                    line.text.pop_back();
                    line.crlf = true;
                }
            }
            if (line.text.size() > kMaxDiffLineBytes) {
                const size_t all = line.text.size();
                size_t keep = kMaxDiffLineBytes;
                while (keep > 0 && (static_cast<unsigned char>(line.text[keep]) & 0xC0) == 0x80)
                    --keep; // do not cut a UTF-8 sequence
                line.text.resize(keep);
                line.text += " \u2026 [" + std::to_string(all - keep) + " bytes not shown]";
                f.linesCut = true;
            }
            hunk.lines.push_back(std::move(line));
            ++total;
        }
        f.hunks.push_back(std::move(hunk));
    }
    if (budget && !full)
        *budget -= total;
}

// The most commits listed on each side of a submodule diff.
constexpr size_t kSubmoduleCommitCap = 100;

// The commits of `include` that `hide` does not reach, newest first, up to the cap.
void submoduleCommits(git_repository* sub, const git_oid& include, const git_oid& hide,
    std::vector<SubmoduleCommit>& out, bool& more)
{
    git_revwalk* rawWalk = nullptr;
    if (git_revwalk_new(&rawWalk, sub) != 0) {
        git_error_clear();
        return;
    }
    Revwalk walk(rawWalk);
    git_revwalk_sorting(walk.get(), GIT_SORT_TOPOLOGICAL | GIT_SORT_TIME);
    if (git_revwalk_push(walk.get(), &include) != 0 || git_revwalk_hide(walk.get(), &hide) != 0) {
        git_error_clear();
        return;
    }
    git_oid oid;
    while (git_revwalk_next(&oid, walk.get()) == 0) {
        if (out.size() >= kSubmoduleCommitCap) {
            more = true;
            break;
        }
        SubmoduleCommit c;
        c.shortId = toOid(oid).shortHex();
        git_commit* rawCommit = nullptr;
        if (git_commit_lookup(&rawCommit, sub, &oid) == 0) {
            Commit commit(rawCommit);
            if (const char* summary = git_commit_summary(commit.get()))
                c.subject = summary;
        }
        out.push_back(std::move(c));
    }
    git_error_clear();
}

using SubmoduleHandle = Handle<git_submodule, git_submodule_free>;

// Fills `f.submoduleDiff` for a changed gitlink. A side that is the working tree takes the checked-out
// HEAD of the submodule as its ID. The commit lists need both IDs in the submodule repository.
void readSubmoduleDiff(
    git_repository* repo, const git_diff_delta* d, DiffKind kind, DiffFile& f, const gg::CancelToken& cancel)
{
    gg::throwIfCancelled(cancel);
    SubmoduleDiff& sd = f.submoduleDiff;
    const bool oldIsWorktree = kind == DiffKind::WorktreeCommit; // that diff is reversed
    const bool newIsWorktree = kind == DiffKind::Unstaged;
    if (d->old_file.mode == GIT_FILEMODE_COMMIT)
        sd.oldId = toOid(d->old_file.id);
    if (d->new_file.mode == GIT_FILEMODE_COMMIT)
        sd.newId = toOid(d->new_file.id);

    // The submodule is found through the repository, not through a path string (non-ASCII paths on Windows).
    git_submodule* rawSm = nullptr;
    if (git_submodule_lookup(&rawSm, repo, f.path().c_str()) != 0) {
        git_error_clear();
        rawSm = nullptr;
    }
    const SubmoduleHandle sm(rawSm);
    git_repository* rawSub = nullptr;
    if (sm) {
        const char* workdir = git_repository_workdir(repo);
        std::error_code ec;
        if (workdir && fs::exists(fs::path(workdir) / f.path() / ".git", ec) && git_submodule_open(&rawSub, sm.get()) != 0) {
            git_error_clear();
            rawSub = nullptr;
        }
    }
    Repository sub(rawSub);
    sd.initialized = rawSub != nullptr;
    if (sub) {
        git_oid head;
        if (git_reference_name_to_id(&head, sub.get(), "HEAD") == 0) {
            if (oldIsWorktree && d->old_file.mode == GIT_FILEMODE_COMMIT)
                sd.oldId = toOid(head);
            if (newIsWorktree && d->new_file.mode == GIT_FILEMODE_COMMIT)
                sd.newId = toOid(head);
        }
        git_error_clear();
    }
    f.oldId = sd.oldId;
    f.newId = sd.newId;
    if (!sub)
        return;

    if ((oldIsWorktree && d->old_file.mode == GIT_FILEMODE_COMMIT)
        || (newIsWorktree && d->new_file.mode == GIT_FILEMODE_COMMIT)) {
        unsigned flags = 0;
        if (sm && git_submodule_status(&flags, repo, git_submodule_name(sm.get()), GIT_SUBMODULE_IGNORE_UNSPECIFIED) == 0)
            sd.dirty = (flags
                           & (GIT_SUBMODULE_STATUS_WD_INDEX_MODIFIED | GIT_SUBMODULE_STATUS_WD_WD_MODIFIED
                               | GIT_SUBMODULE_STATUS_WD_UNTRACKED))
                != 0;
        git_error_clear();
    }

    // A new or deleted submodule has no range to list.
    if (sd.oldId.isNull() || sd.newId.isNull())
        return;
    const git_oid oldGit = toGit(sd.oldId);
    const git_oid newGit = toGit(sd.newId);
    auto known = [&](const git_oid& id) {
        git_commit* raw = nullptr;
        const bool found = git_commit_lookup(&raw, sub.get(), &id) == 0;
        git_commit_free(raw);
        git_error_clear();
        return found;
    };
    if (!known(oldGit) || !known(newGit)) {
        sd.commitsMissing = true;
        return;
    }
    submoduleCommits(sub.get(), newGit, oldGit, sd.added, sd.addedMore);
    submoduleCommits(sub.get(), oldGit, newGit, sd.removed, sd.removedMore);
}

// A conflicted path in the working tree view: the diff of our side (stage 2) against the working file, so the
// conflict markers show as added lines. Without stage 2, without a text working file or without a change the
// file keeps no hunks (the panel then shows a note).
void readConflictedWorktree(git_repository* repo, const std::string& path, const git_diff_options& opts, DiffFile& f,
    bool full)
{
    const char* wd = git_repository_workdir(repo);
    if (!wd)
        return;
    git_index* ri = nullptr;
    check(git_repository_index(&ri, repo), "git_repository_index");
    Index idx(ri);
    git_index_read(idx.get(), 0);
    const git_index_entry *anc = nullptr, *ours = nullptr, *theirs = nullptr;
    if (git_index_conflict_get(&anc, &ours, &theirs, idx.get(), path.c_str()) != 0 || !ours) {
        git_error_clear();
        return;
    }
    const fs::path file = fs::path(wd) / path;
    std::error_code ec;
    if (!fs::is_regular_file(file, ec) || fs::file_size(file, ec) > kMaxTextBytes)
        return;
    Blob blob = lookupBlob(repo, ours->id);
    std::string text = readFileText(file);
    // The blob holds the stored form (LF for a text file with autocrlf or eol attributes): bring the working file
    // to the same form first, as a diff of the index against the working tree does.
    text = toStoredForm(repo, path, std::move(text));
    git_patch* rawPatch = nullptr;
    check(git_patch_from_blob_and_buffer(&rawPatch, blob.get(), path.c_str(), text.data(), text.size(), path.c_str(), &opts),
        "git_patch_from_blob_and_buffer");
    Patch patch(rawPatch);
    f.oldId = toOid(ours->id);
    f.binary = (git_patch_get_delta(patch.get())->flags & GIT_DIFF_FLAG_BINARY) != 0;
    f.oldSize = static_cast<std::uint64_t>(git_blob_rawsize(blob.get()));
    f.newSize = text.size();
    size_t ctxLines = 0, adds = 0, dels = 0;
    git_patch_line_stats(&ctxLines, &adds, &dels, patch.get());
    f.additions = static_cast<int>(adds);
    f.deletions = static_cast<int>(dels);
    readHunks(patch.get(), f, full);
    if (!f.binary && !f.truncated && !f.linesCut && f.oldSize <= kMaxTextBytes) {
        f.oldText = splitText(blobContent(blob.get()));
        f.newText = splitText(text);
    }
}

} // namespace

DiffPtr readDiff(git_repository* repo, const DiffQuery& q, const gg::CancelToken& cancel)
{
    gg::assertNotUiThread("readDiff");
    auto result = std::make_shared<DiffResult>();
    result->query = q;

    git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
    opts.context_lines = static_cast<std::uint32_t>(std::max(0, q.context));
    opts.interhunk_lines = 0;
    opts.flags = GIT_DIFF_INCLUDE_TYPECHANGE;
    if (q.whitespace == Whitespace::IgnoreChanges)
        opts.flags |= GIT_DIFF_IGNORE_WHITESPACE_CHANGE;
    else if (q.whitespace == Whitespace::IgnoreAll)
        opts.flags |= GIT_DIFF_IGNORE_WHITESPACE;
    const bool worktree = q.kind == DiffKind::Unstaged;
    if (worktree)
        opts.flags |= GIT_DIFF_INCLUDE_UNTRACKED | GIT_DIFF_RECURSE_UNTRACKED_DIRS | GIT_DIFF_SHOW_UNTRACKED_CONTENT;
    opts.payload = const_cast<gg::CancelToken*>(&cancel);
    opts.progress_cb = [](const git_diff*, const char*, const char*, void* payload) -> int {
        return static_cast<gg::CancelToken*>(payload)->cancelled() ? GIT_EUSER : 0;
    };
    // Exact paths limit the scan: a literal pathspec (no `[`, `*` or `?` match) lets libgit2 skip the rest
    // of the tree and the working tree. A rename needs both of its paths, so the query names the old one.
    // The filter below stays as a safety net.
    std::vector<std::string> pathspec;
    if (q.kind != DiffKind::Stages && q.kind != DiffKind::Term) {
        auto addPath = [&](const std::string& p) {
            if (!p.empty() && std::find(pathspec.begin(), pathspec.end(), p) == pathspec.end())
                pathspec.push_back(p);
        };
        addPath(q.path);
        if (!q.path.empty())
            addPath(q.oldPath);
        for (const auto& p : q.paths)
            addPath(p);
    }
    std::vector<char*> pathspecPtrs;
    for (auto& p : pathspec)
        pathspecPtrs.push_back(p.data());
    if (!pathspecPtrs.empty()) {
        opts.pathspec.strings = pathspecPtrs.data();
        opts.pathspec.count = pathspecPtrs.size();
        opts.flags |= GIT_DIFF_DISABLE_PATHSPEC_MATCH;
    }
    if (q.kind != DiffKind::Stages && q.kind != DiffKind::Term) {
        const auto config = gg::git2::repositoryConfig(repo);
        if (gg::git2::configBool(config.get(), "core.ignorecase").value_or(false))
            opts.flags |= GIT_DIFF_IGNORE_CASE;
    }

    git_diff* raw = nullptr;
    Tree a, b;
    Index index;
    switch (q.kind) {
    case DiffKind::Commit:
        a = parentTree(repo, q.a, 0);
        b = treeOf(repo, q.a);
        check(git_diff_tree_to_tree(&raw, repo, a.get(), b.get(), &opts), "git_diff_tree_to_tree");
        break;
    case DiffKind::Commits: {
        Oid old = q.a;
        if (!q.against.empty()) {
            const auto resolved = gg::git2::resolve(repo, q.against);
            if (!resolved) {
                result->error = "Unknown revision: " + q.against;
                return result;
            }
            old = toOid(*resolved);
            try {
                a = treeOf(repo, old);
            } catch (const gg::git2::Error&) {
                result->error = "Not a commit: " + q.against;
                return result;
            }
        } else {
            a = treeOf(repo, old);
        }
        b = treeOf(repo, q.b);
        check(git_diff_tree_to_tree(&raw, repo, a.get(), b.get(), &opts), "git_diff_tree_to_tree");
        break;
    }
    case DiffKind::WorktreeCommit: {
        // libgit2 diffs a tree against the working tree; reversed, the working tree is the old side.
        b = treeOf(repo, q.b);
        git_index* ri = nullptr;
        check(git_repository_index(&ri, repo), "git_repository_index");
        index.reset(ri);
        git_index_read(index.get(), 0);
        opts.flags |= GIT_DIFF_REVERSE;
        check(git_diff_tree_to_workdir_with_index(&raw, repo, b.get(), &opts), "git_diff_tree_to_workdir_with_index");
        break;
    }
    case DiffKind::Staged: {
        git_oid head;
        if (git_reference_name_to_id(&head, repo, "HEAD") == 0)
            a = treeOf(repo, toOid(head));
        git_index* ri = nullptr;
        check(git_repository_index(&ri, repo), "git_repository_index");
        index.reset(ri);
        git_index_read(index.get(), 0);
        check(git_diff_tree_to_index(&raw, repo, a.get(), index.get(), &opts), "git_diff_tree_to_index");
        break;
    }
    case DiffKind::Unstaged: {
        git_index* ri = nullptr;
        check(git_repository_index(&ri, repo), "git_repository_index");
        index.reset(ri);
        git_index_read(index.get(), 0);
        check(git_diff_index_to_workdir(&raw, repo, index.get(), &opts), "git_diff_index_to_workdir");
        break;
    }
    case DiffKind::StashWorktree:
        a = parentTree(repo, q.a, 1); // index commit
        b = treeOf(repo, q.a);
        check(git_diff_tree_to_tree(&raw, repo, a.get(), b.get(), &opts), "git_diff_tree_to_tree");
        break;
    case DiffKind::StashIndex:
        a = parentTree(repo, q.a, 0); // base
        b = parentTree(repo, q.a, 1); // index commit
        check(git_diff_tree_to_tree(&raw, repo, a.get(), b.get(), &opts), "git_diff_tree_to_tree");
        break;
    case DiffKind::StashUntracked:
        b = parentTree(repo, q.a, 2);
        check(git_diff_tree_to_tree(&raw, repo, nullptr, b.get(), &opts), "git_diff_tree_to_tree");
        break;
    case DiffKind::Stages:
    case DiffKind::Term:
        break;
    }
    // A patch between two buffers or blobs, as one DiffFile.
    auto patchFile = [&](git_patch* rawPatch, const git_oid* oldId, const git_oid* newId) {
        Patch patch(rawPatch);
        DiffFile f;
        f.oldPath = f.newPath = q.path;
        f.kind = ChangeKind::Conflicted;
        if (oldId)
            f.oldId = toOid(*oldId);
        if (newId)
            f.newId = toOid(*newId);
        readHunks(patch.get(), f, true);
        result->files.push_back(std::move(f));
    };
    if (q.kind == DiffKind::Term) {
        // The file's content: the committed blob, or the working tree file.
        std::string text;
        if (!q.a.isNull()) {
            Commit c = lookupCommit(repo, toGit(q.a));
            Tree t = commitTree(c.get());
            git_tree_entry* rawEntry = nullptr;
            check(git_tree_entry_bypath(&rawEntry, t.get(), q.path.c_str()), "git_tree_entry_bypath");
            TreeEntry e(rawEntry);
            Blob blob = lookupBlob(repo, *git_tree_entry_id(e.get()));
            text = blobContent(blob.get());
        } else if (const char* wd = git_repository_workdir(repo)) {
            text = readFileText(std::filesystem::path(wd) / q.path);
        }
        const std::string base = gg::markers::takeBase(text);
        const std::string side = gg::markers::takeSide(text, q.stageB);
        git_patch* rawPatch = nullptr;
        check(git_patch_from_buffers(&rawPatch, base.data(), base.size(), q.path.c_str(), side.data(), side.size(),
                  q.path.c_str(), &opts),
            "git_patch_from_buffers");
        patchFile(rawPatch, nullptr, nullptr);
        return result;
    }
    if (q.kind == DiffKind::Stages) {
        // Blob-to-blob diff between two index stages of a conflicted path.
        git_index* ri = nullptr;
        check(git_repository_index(&ri, repo), "git_repository_index");
        Index idx(ri);
        git_index_read(idx.get(), 0);
        const git_index_entry* stages[4] = {};
        check(git_index_conflict_get(&stages[1], &stages[2], &stages[3], idx.get(), q.path.c_str()), "git_index_conflict_get");
        auto blobOf = [&](int n) -> Blob {
            if (!stages[n]) // n is 1, 2 or 3; a side may be missing (added by one side)
                return Blob();
            return lookupBlob(repo, stages[n]->id);
        };
        Blob blobA = blobOf(q.stageA);
        Blob blobB = blobOf(q.stageB);
        git_patch* rawPatch = nullptr;
        check(git_patch_from_blobs(&rawPatch, blobA.get(), q.path.c_str(), blobB.get(), q.path.c_str(), &opts),
            "git_patch_from_blobs");
        patchFile(rawPatch, blobA ? git_blob_id(blobA.get()) : nullptr, blobB ? git_blob_id(blobB.get()) : nullptr);
        return result;
    }
    Diff diff(raw);
    gg::throwIfCancelled(cancel);
    git_diff_find_options fo = GIT_DIFF_FIND_OPTIONS_INIT;
    fo.flags = GIT_DIFF_FIND_RENAMES | GIT_DIFF_FIND_COPIES;
    if (worktree)
        fo.flags |= GIT_DIFF_FIND_FOR_UNTRACKED;
    git_diff_find_similar(diff.get(), &fo);

    const size_t count = git_diff_num_deltas(diff.get());
    size_t lineBudget = kMaxDiffTotalLines;
    for (size_t i = 0; i < count; ++i) {
        gg::throwIfCancelled(cancel);
        const git_diff_delta* d = git_diff_get_delta(diff.get(), i);
        const std::string newPath = d->new_file.path;
        const std::string oldPath = d->old_file.path;
        if (!q.path.empty() && q.path != newPath && q.path != oldPath)
            continue;
        if (!q.paths.empty() && std::find(q.paths.begin(), q.paths.end(), newPath) == q.paths.end()
            && std::find(q.paths.begin(), q.paths.end(), oldPath) == q.paths.end())
            continue;
        DiffFile f;
        f.oldPath = oldPath;
        f.newPath = newPath;
        f.kind = kindFromDelta(d->status);
        if (d->status == GIT_DELTA_UNTRACKED)
            f.kind = ChangeKind::Untracked;
        f.oldMode = d->old_file.mode;
        f.newMode = d->new_file.mode;
        f.oldId = toOid(d->old_file.id);
        f.newId = toOid(d->new_file.id);
        f.submodule = d->old_file.mode == GIT_FILEMODE_COMMIT || d->new_file.mode == GIT_FILEMODE_COMMIT;
        if (f.submodule && q.withHunks)
            readSubmoduleDiff(repo, d, q.kind, f, cancel);
        f.image = isImagePath(f.path());
        if (f.image && q.withHunks) {
            f.oldImage = blobImageDims(repo, d->old_file.id);
            if (worktree) // (a bare repository has no working tree to diff)
                f.newImage = fileImageDims(fs::path(git_repository_workdir(repo)) / newPath);
            else
                f.newImage = blobImageDims(repo, d->new_file.id);
        }
        f.oldSize = static_cast<std::uint64_t>(d->old_file.size);
        f.newSize = static_cast<std::uint64_t>(d->new_file.size);

        if (q.withHunks && !f.submodule && worktree && d->status == GIT_DELTA_CONFLICTED) {
            readConflictedWorktree(repo, newPath, opts, f, q.full);
        } else if (q.withHunks && !f.submodule) {
            git_patch* rawPatch = nullptr;
            if (git_patch_from_diff(&rawPatch, diff.get(), i) == 0 && rawPatch) {
                Patch patch(rawPatch);
                const git_diff_delta* pd = git_patch_get_delta(patch.get());
                f.binary = (pd->flags & GIT_DIFF_FLAG_BINARY) != 0;
                // The patch loaded both sides: their sizes are known now (the tree diff's may be 0).
                f.oldSize = static_cast<std::uint64_t>(pd->old_file.size);
                f.newSize = static_cast<std::uint64_t>(pd->new_file.size);
                size_t ctxLines = 0, adds = 0, dels = 0;
                git_patch_line_stats(&ctxLines, &adds, &dels, patch.get());
                f.additions = static_cast<int>(adds);
                f.deletions = static_cast<int>(dels);
                readHunks(patch.get(), f, q.full, &lineBudget);
                Buf buf;
                if (!f.truncated && git_patch_to_buf(&buf.buf, patch.get()) == 0)
                    result->patch += buf.str();
            }
            // Full texts for context expansion.
            if (!f.binary && !f.truncated && !f.linesCut && !q.path.empty()) {
                const auto oldText = blobText(repo, d->old_file.id);
                std::optional<std::string> newText;
                if (worktree) { // (a bare repository has no working tree to diff)
                    const fs::path p = fs::path(git_repository_workdir(repo)) / newPath;
                    std::error_code ec;
                    if (fs::is_regular_file(p, ec) && fs::file_size(p, ec) <= kMaxTextBytes)
                        newText = readFileText(p);
                } else {
                    newText = blobText(repo, d->new_file.id);
                }
                // Both texts or none: a missing side leaves no base for the context lines.
                if (oldText && newText) {
                    f.oldText = splitText(*oldText);
                    f.newText = splitText(*newText);
                }
            }
        }
        result->files.push_back(std::move(f));
    }
    return result;
}

// ---- Blame -------------------------------------------------------------------------------------

BlamePtr readBlame(git_repository* repo, const BlameQuery& q, const gg::CancelToken& cancel)
{
    gg::assertNotUiThread("readBlame");
    constexpr size_t kMaxBlameLines = 50000;
    auto result = std::make_shared<BlameResult>();
    result->query = q;

    git_blame_options opts = GIT_BLAME_OPTIONS_INIT;
    opts.flags = GIT_BLAME_USE_MAILMAP;
    git_oid start;
    std::string content;
    const bool worktree = q.commit.isNull();
    if (!worktree) {
        start = toGit(q.commit);
        if (q.beforeCommit) {
            Commit c = lookupCommit(repo, start);
            if (git_commit_parentcount(c.get()) == 0)
                throw std::runtime_error("The commit has no parent: nothing before this change");
            start = *git_commit_parent_id(c.get(), 0);
            result->query.commit = toOid(start);
            result->query.beforeCommit = false;
            // Follow a rename: in the parent the file may have another name.
            Commit parent = lookupCommit(repo, start);
            Tree parentTree = commitTree(parent.get());
            git_tree_entry* probe = nullptr;
            if (git_tree_entry_bypath(&probe, parentTree.get(), q.path.c_str()) == 0) {
                git_tree_entry_free(probe);
            } else {
                git_error_clear();
                Tree tree = commitTree(c.get());
                git_diff* rawDiff = nullptr;
                check(git_diff_tree_to_tree(&rawDiff, repo, parentTree.get(), tree.get(), nullptr), "git_diff_tree_to_tree");
                Diff renames(rawDiff);
                git_diff_find_options fo = GIT_DIFF_FIND_OPTIONS_INIT;
                fo.flags = GIT_DIFF_FIND_RENAMES | GIT_DIFF_FIND_COPIES;
                git_diff_find_similar(renames.get(), &fo);
                bool found = false;
                for (size_t i = 0; i < git_diff_num_deltas(renames.get()); ++i) {
                    const git_diff_delta* d = git_diff_get_delta(renames.get(), i);
                    if ((d->status == GIT_DELTA_RENAMED || d->status == GIT_DELTA_COPIED) && q.path == d->new_file.path) {
                        result->query.path = d->old_file.path;
                        found = true;
                    }
                }
                if (!found)
                    throw std::runtime_error("The file did not exist before this change");
            }
        }
        opts.newest_commit = start;
        Commit c = lookupCommit(repo, start);
        Tree t = commitTree(c.get());
        git_tree_entry* rawEntry = nullptr;
        check(git_tree_entry_bypath(&rawEntry, t.get(), result->query.path.c_str()), "git_tree_entry_bypath");
        TreeEntry entry(rawEntry);
        Blob blob = lookupBlob(repo, *git_tree_entry_id(entry.get()));
        if (static_cast<std::uint64_t>(git_blob_rawsize(blob.get())) > kMaxTextBytes)
            throw std::runtime_error("The file is too large to blame");
        content = blobContent(blob.get());
    } else {
        const char* wd = git_repository_workdir(repo);
        if (!wd)
            throw std::runtime_error("A bare repository has no working tree to blame");
        const fs::path file = fs::path(wd) / q.path;
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        if (!ec && size > kMaxTextBytes) // (a missing file reads as empty)
            throw std::runtime_error("The file is too large to blame");
        content = readFileText(file);
    }
    gg::throwIfCancelled(cancel);

    git_blame* rawBlame = nullptr;
    const int rc = git_blame_file(&rawBlame, repo, result->query.path.c_str(), &opts);
    Blame base(rawBlame);
    Blame blame;
    if (rc < 0) {
        // A file that exists only in the working tree has no history at all.
        if (!worktree)
            check(rc, "git_blame_file");
        git_error_clear();
    } else if (worktree) {
        git_blame* rawBuf = nullptr;
        // The blame holds the stored form: a CRLF working file would differ from it on every line.
        const std::string stored = toStoredForm(repo, result->query.path, content);
        check(git_blame_buffer(&rawBuf, base.get(), stored.data(), stored.size()), "git_blame_buffer");
        blame.reset(rawBuf);
    }
    git_blame* use = worktree ? blame.get() : base.get();
    gg::throwIfCancelled(cancel);

    const auto lines = splitText(content);
    std::map<std::string, std::pair<std::string, std::int64_t>> commitInfo; // hex → summary/time
    for (size_t i = 0; i < lines->size(); ++i) {
        if (i >= kMaxBlameLines) {
            result->truncated = true;
            break;
        }
        if ((i & 1023) == 0)
            gg::throwIfCancelled(cancel);
        BlameLine line;
        line.lineNo = static_cast<int>(i + 1);
        line.text = (*lines)[i];
        const git_blame_hunk* h = git_blame_get_hunk_byline(use, i + 1);
        if (h && !git_oid_is_zero(&h->final_commit_id)) {
            line.commit = toOid(h->final_commit_id);
            line.origPath = h->orig_path;
            line.origLine = static_cast<int>(h->orig_start_line_number + (i + 1 - h->final_start_line_number));
            if (h->final_signature) {
                line.author = h->final_signature->name;
                line.time = h->final_signature->when.time;
            }
            const std::string key = line.commit.hex();
            auto it = commitInfo.find(key);
            if (it == commitInfo.end()) {
                std::string summary;
                git_commit* rc2 = nullptr;
                if (git_commit_lookup(&rc2, repo, &h->final_commit_id) == 0) {
                    const char* s = git_commit_summary(rc2);
                    summary = s ? s : "";
                    git_commit_free(rc2);
                }
                it = commitInfo.emplace(key, std::make_pair(summary, line.time)).first;
            }
            line.summary = it->second.first;
        } else {
            line.origPath = q.path;
            line.origLine = line.lineNo;
            line.author = "Not committed yet";
        }
        result->lines.push_back(std::move(line));
    }
    return result;
}

// ---- Reflog / details / summary ----------------------------------------------------------------

ReflogPtr readReflog(git_repository* repo, const std::string& ref)
{
    gg::assertNotUiThread("readReflog");
    auto result = std::make_shared<ReflogResult>();
    result->ref = ref;
    git_reflog* raw = nullptr;
    if (git_reflog_read(&raw, repo, ref.c_str()) != 0) {
        git_error_clear();
        return result;
    }
    Reflog log(raw);
    const size_t n = git_reflog_entrycount(log.get());
    for (size_t i = 0; i < n; ++i) {
        const git_reflog_entry* e = git_reflog_entry_byindex(log.get(), i);
        ReflogEntry entry;
        entry.oldId = toOid(*git_reflog_entry_id_old(e));
        entry.newId = toOid(*git_reflog_entry_id_new(e));
        const char* msg = git_reflog_entry_message(e);
        entry.message = msg ? msg : "";
        const git_signature* sig = git_reflog_entry_committer(e); // always parsed with the entry
        entry.committer = sig->name;
        entry.time = sig->when.time;
        result->entries.push_back(std::move(entry));
    }
    return result;
}

CommitDetailsPtr readCommitDetails(git_repository* repo, const Oid& id)
{
    gg::assertNotUiThread("readCommitDetails");
    auto d = std::make_shared<CommitDetails>();
    d->id = id;
    const git_oid oid = toGit(id);
    Commit c = lookupCommit(repo, oid);
    d->message = commitMessage(c.get());
    const git_signature* a = git_commit_author(c.get());
    const git_signature* m = git_commit_committer(c.get());
    d->authorName = a->name;
    d->authorEmail = a->email;
    d->authorTime = a->when.time;
    d->authorOffset = a->when.offset;
    d->committerName = m->name;
    d->committerEmail = m->email;
    d->committerTime = m->when.time;
    for (unsigned i = 0; i < git_commit_parentcount(c.get()); ++i)
        d->parents.push_back(toOid(*git_commit_parent_id(c.get(), i)));
    d->published = isPublished(repo, oid);
    return d;
}

RepoSummary readSummary(const fs::path& path)
{
    RepoSummary s;
    s.path = path;
    std::error_code ec;
    const fs::file_status status = fs::status(path, ec);
    if (status.type() == fs::file_type::not_found) {
        s.health = RepoSummary::Health::Missing;
        return s;
    }
    if (ec) {
        s.health = RepoSummary::Health::Unreadable;
        return s;
    }
    if (status.type() != fs::file_type::directory) {
        s.health = RepoSummary::Health::NotRepo;
        return s;
    }
    git_repository* raw = nullptr;
    if (git_repository_open_ext(&raw, path.string().c_str(), GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr) != 0) {
        git_error_clear();
        s.health = RepoSummary::Health::NotRepo;
        return s;
    }
    Repository repo(raw);
    s.exists = true;
    s.health = RepoSummary::Health::Ok;
    s.detached = git_repository_head_detached(repo.get()) == 1;
    if (const std::string target = headTarget(repo.get()); !target.empty()) {
        s.branch = stripPrefix(target, "refs/heads/");
        Buf up;
        if (git_branch_upstream_name(&up.buf, repo.get(), target.c_str()) == 0) {
            s.upstream = stripPrefix(up.str(), "refs/remotes/");
            Buf upRemote;
            if (git_branch_remote_name(&upRemote.buf, repo.get(), up.str().c_str()) == 0)
                s.upstreamRemote = upRemote.str();
            else
                git_error_clear();
            git_oid local, remote;
            if (git_reference_name_to_id(&local, repo.get(), target.c_str()) == 0
                && git_reference_name_to_id(&remote, repo.get(), up.str().c_str()) == 0) {
                cappedAheadBehind(repo.get(), local, remote, s.ahead, s.behind);
            }
        }
    }
    // No index scan: a summary is read for every listed repository.
    s.submodules = readSubmodules(repo.get(), false);
    // The worktrees too (GG-15): the row of a listed repository has them below it, as it has its submodules.
    s.worktrees = readWorktrees(repo.get(), fs::path(git_repository_commondir(repo.get())).lexically_normal(), std::string());
    git_error_clear();
    return s;
}

// ---- Fast worktree read (GG-21) -----------------------------------------------------------------

namespace {

// The target of a "gitdir: <path>" line in `file`, or "" when the file has no such line.
// A relative target is relative to the folder of `file`.
fs::path readGitdirTarget(const fs::path& file)
{
    const std::string text = gg::trim(readFileText(file));
    if (text.rfind("gitdir:", 0) != 0)
        return {};
    fs::path target = fs::path(gg::trim(text.substr(7)));
    if (target.empty())
        return {};
    if (target.is_relative())
        target = file.parent_path() / target;
    return target.lexically_normal();
}

// The id that the branch `branch` has: the loose ref first, then packed-refs. Null when there is none.
Oid readBranchId(const fs::path& common, const std::string& branch)
{
    const std::string ref = "refs/heads/" + branch;
    const std::string loose = gg::trim(readFileText(common / ref));
    if (!loose.empty() && loose.rfind("ref:", 0) != 0)
        return Oid::fromHex(loose);
    std::istringstream packed(readFileText(common / "packed-refs"));
    std::string line;
    while (std::getline(packed, line)) {
        if (line.empty() || line[0] == '#' || line[0] == '^')
            continue;
        const size_t space = line.find(' ');
        if (space == std::string::npos)
            continue;
        if (gg::trim(line.substr(space + 1)) == ref)
            return Oid::fromHex(line.substr(0, space));
    }
    return {};
}

// The last value of the key `wanted` (lower case) in the [core] section of the file `common`/config: a small
// parse. The key is not case sensitive. It does not follow includes. A key with no "=" has the value "true".
std::optional<std::string> readCoreValue(const fs::path& common, const std::string& wanted)
{
    std::istringstream in(readFileText(common / "config"));
    std::string line;
    bool inCore = false;
    std::optional<std::string> found;
    while (std::getline(in, line)) {
        const std::string text = gg::trim(line);
        if (text.empty() || text[0] == '#' || text[0] == ';')
            continue;
        if (text[0] == '[') {
            const size_t close = text.find(']');
            // "[core]" only: a subsection like [core "x"] is another section.
            inCore = close != std::string::npos && gg::toLower(gg::trim(text.substr(1, close - 1))) == "core";
            // A key can follow the header on the same line.
            if (!inCore || close + 1 >= text.size())
                continue;
            line = text.substr(close + 1);
        } else if (!inCore) {
            continue;
        } else {
            line = text;
        }
        const size_t eq = line.find('=');
        const std::string key = gg::toLower(gg::trim(line.substr(0, eq)));
        if (key != wanted)
            continue;
        std::string value = eq == std::string::npos ? std::string("true") : line.substr(eq + 1);
        if (const size_t comment = value.find_first_of("#;"); comment != std::string::npos)
            value.resize(comment);
        found = gg::trim(value);
    }
    return found;
}

// The value of core.bare in the file `common`/config. False when there is no value.
bool readCoreBare(const fs::path& common)
{
    auto value = readCoreValue(common, "bare");
    if (!value)
        return false;
    for (auto& c : *value)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return *value == "true" || *value == "yes" || *value == "on" || *value == "1";
}

// The main worktree path: the common dir itself when it is bare. Else core.worktree, which a submodule has
// (the common dir is <super>/.git/modules/<name>). Else the parent of the parent of the common dir.
// `common` ends with a separator, as libgit2 gives it.
fs::path mainWorktreePath(const fs::path& common, bool bare)
{
    if (bare)
        return common;
    if (auto wt = readCoreValue(common, "worktree"); wt && !wt->empty())
        return (common / *wt).lexically_normal();
    return common.parent_path().parent_path();
}

// Sets the branch and the head id of `info` from the HEAD file `headFile`.
void readHeadFile(const fs::path& common, const fs::path& headFile, WorktreeInfo& info)
{
    info.branch = headFileBranch(headFile, info.head);
    if (!info.branch.empty())
        info.head = readBranchId(common, info.branch);
}

} // namespace

std::vector<WorktreeInfo> readWorktreesFast(const fs::path& repoPath)
{
    std::vector<WorktreeInfo> out;
    try {
        std::error_code ec;
        fs::path common;
        fs::path start = repoPath.lexically_normal();
        if (start.filename().empty())
            start = start.parent_path();
        const fs::path dotGit = start / ".git";
        if (fs::is_directory(dotGit, ec)) {
            common = dotGit;
        } else if (fs::is_regular_file(dotGit, ec)) {
            // A linked worktree or a submodule: the file names the git dir. A linked one has a commondir file.
            const fs::path gitDir = readGitdirTarget(dotGit);
            if (gitDir.empty())
                return out;
            const std::string commonText = gg::trim(readFileText(gitDir / "commondir"));
            common = commonText.empty() ? gitDir : (gitDir / fs::path(commonText)).lexically_normal();
        } else if (fs::exists(start / "HEAD", ec) && fs::is_directory(start / "objects", ec)) {
            common = start;
        } else {
            return out;
        }
        // The main path as readWorktrees makes it, from the common dir with a trailing separator as libgit2 gives it:
        // the dir itself when it is bare, else the parent of the parent. The two reads must agree, or a row would
        // change its path when the summary is read anew. A separate git dir has the odd value of libgit2.
        const fs::path commonSlash = common / "";
        const bool bare = readCoreBare(common);
        WorktreeInfo main;
        main.name = "main";
        main.isMain = true;
        main.bare = bare;
        main.path = mainWorktreePath(commonSlash, bare);
        readHeadFile(common, common / "HEAD", main);
        out.push_back(std::move(main));

        std::vector<std::string> names;
        for (fs::directory_iterator it(common / "worktrees", ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code typeEc;
            if (it->is_directory(typeEc))
                names.push_back(it->path().filename().string());
        }
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            const fs::path dir = common / "worktrees" / name;
            const fs::path gitFile = fs::path(gg::trim(readFileText(dir / "gitdir")));
            if (gitFile.empty())
                continue;
            WorktreeInfo info;
            info.name = name;
            info.path = (gitFile.is_relative() ? dir / gitFile : gitFile).parent_path().lexically_normal();
            info.locked = fs::exists(dir / "locked", ec);
            if (info.locked)
                info.lockReason = gg::trim(readFileText(dir / "locked"));
            info.missing = !fs::exists(info.path, ec);
            info.prunable = !info.locked && info.missing;
            readHeadFile(common, dir / "HEAD", info);
            out.push_back(std::move(info));
        }
    } catch (const std::exception&) {
        out.clear();
    }
    return out;
}

// Counts the image bytes that readDiff hands to the image parser (a test hook: it must stay near the prefix size).
std::atomic<std::uint64_t> gImageBytesRead{0};

// Counts the opens of a submodule repository by readSubmodules (a test hook for the cache below).
std::atomic<int> gSubmoduleOpens{0};

namespace {
// The scan of one submodule, kept while its HEAD and refs are the same. The key is the HEAD file (content and
// mtime), the file of the branch it names, packed-refs, the index and .gitmodules mtimes, all read with a stat or a small read
// and no open of the repository. The cache lives for the process. It has a mutex: the snapshot reader and the
// repository list reader call readSubmodules on different threads.
// shortcut: a scan with nested submodules is not cached (their state has more files), upgrade if that costs.
struct SubmoduleScan {
    std::string sig;
    std::string branch;
    Oid head;
};
std::mutex gSubmoduleCacheMutex;
std::map<std::string, SubmoduleScan> gSubmoduleCache;

std::string mtimeText(const fs::path& p)
{
    std::error_code ec;
    const auto t = fs::last_write_time(p, ec);
    return ec ? "-" : std::to_string(t.time_since_epoch().count());
}

// "" when the git directory or HEAD cannot be read.
std::string submoduleSignature(const fs::path& dir, bool scanIndex)
{
    fs::path gitDir = dir / ".git";
    std::error_code ec;
    if (fs::is_regular_file(gitDir, ec)) {
        const std::string text = gg::trim(readFileText(gitDir));
        if (text.rfind("gitdir:", 0) != 0)
            return {};
        gitDir = (dir / gg::trim(text.substr(7))).lexically_normal();
    }
    const std::string head = gg::trim(readFileText(gitDir / "HEAD"));
    if (head.empty())
        return {};
    std::string sig = (scanIndex ? "i|" : "n|") + head + "|" + mtimeText(gitDir / "HEAD") + "|" + mtimeText(gitDir / "index")
        + "|" + mtimeText(gitDir / "packed-refs") + "|" + mtimeText(dir / ".gitmodules");
    if (head.rfind("ref: ", 0) == 0)
        sig += "|" + gg::trim(readFileText(gitDir / head.substr(5)));
    return sig;
}
} // namespace

// The form of a repository path in the repository list (as normalizeRepoPath in the app), made on the worker.
static std::string submoduleKey(const fs::path& path)
{
    std::error_code ec;
    fs::path p = fs::weakly_canonical(fs::absolute(path, ec), ec);
    if (ec)
        p = path.lexically_normal();
    std::string out = p.string();
    const size_t root = std::max<size_t>(p.root_path().string().size(), 1);
    while (out.size() > root && (out.back() == '/' || out.back() == '\\'))
        out.pop_back();
    return out;
}

// Fills the branch, the HEAD and the nested submodules of `info` from the opened repository `sub` of the submodule.
static void readSubmoduleState(SubmoduleInfo& info, git_repository* sub, bool scanIndex, int depth)
{
    try {
        // Throws when the lookup of HEAD fails: the row stays, without a branch.
        if (const std::string target = headTarget(sub); !target.empty())
            info.branch = stripPrefix(target, "refs/heads/");
    } catch (...) {
    }
    git_oid oid;
    if (git_reference_name_to_id(&oid, sub, "HEAD") == 0)
        info.head = toOid(oid);
    if (depth < 8)
        info.children = readSubmodules(sub, scanIndex, depth + 1);
}

// Fills `info` from the submodule repository that `open` opens, or from the cache when its signature is the same.
template <class Open>
static void readSubmoduleCached(SubmoduleInfo& info, Open open, bool scanIndex, int depth)
{
    const std::string sig = submoduleSignature(info.path, scanIndex);
    if (!sig.empty()) {
        const std::lock_guard lock(gSubmoduleCacheMutex);
        if (auto it = gSubmoduleCache.find(info.key); it != gSubmoduleCache.end() && it->second.sig == sig) {
            info.branch = it->second.branch;
            info.head = it->second.head;
            return;
        }
    }
    git_repository* rawSub = nullptr;
    if (open(&rawSub) != 0)
        return;
    ++gSubmoduleOpens;
    Repository sub(rawSub);
    readSubmoduleState(info, sub.get(), scanIndex, depth);
    if (sig.empty() || !info.children.empty())
        return;
    const std::lock_guard lock(gSubmoduleCacheMutex);
    if (gSubmoduleCache.size() > 4096)
        gSubmoduleCache.clear();
    gSubmoduleCache[info.key] = {sig, info.branch, info.head};
}

// The paths of the gitlink entries (mode 160000) of the index, for a repository that has no .gitmodules file.
static std::vector<std::string> gitlinkPaths(git_repository* repo)
{
    std::vector<std::string> paths;
    git_index* rawIndex = nullptr;
    if (git_repository_index(&rawIndex, repo) != 0)
        return paths;
    Index index(rawIndex);
    const size_t n = git_index_entrycount(index.get());
    for (size_t i = 0; i < n; ++i) {
        const git_index_entry* e = git_index_get_byindex(index.get(), i);
        if (e && e->mode == static_cast<std::uint32_t>(GIT_FILEMODE_COMMIT) && git_index_entry_stage(e) == 0)
            paths.emplace_back(e->path);
    }
    return paths;
}

std::vector<SubmoduleInfo> readSubmodules(git_repository* repo, bool scanIndex, int depth)
{
    struct Context {
        git_repository* repo;
        bool scanIndex;
        int depth;
        std::vector<SubmoduleInfo>* out;
    };
    std::vector<SubmoduleInfo> result;
    try {
        if (!repo || !git_repository_workdir(repo))
            return result; // bare repository
        std::error_code exists;
        if (!fs::exists(fs::path(git_repository_workdir(repo)) / ".gitmodules", exists)) {
            // No .gitmodules file: no submodules, so the (costly) walk over the index is not needed for a summary.
            if (!scanIndex)
                return result;
            // The submodule list of the open repository: the gitlink entries of the index are the submodules (the
            // .gitmodules file was deleted). The row says so.
            for (const std::string& name : gitlinkPaths(repo)) {
                SubmoduleInfo info;
                info.name = name;
                info.path = (fs::path(git_repository_workdir(repo)) / name).lexically_normal();
                info.key = submoduleKey(info.path);
                info.gitmodulesMissing = true;
                std::error_code ec;
                info.missing = !fs::exists(info.path, ec);
                info.initialized = !info.missing && fs::exists(info.path / ".git", ec);
                if (info.initialized)
                    readSubmoduleCached(info, [&](git_repository** r) {
                        return git_repository_open_ext(r, info.path.string().c_str(), GIT_REPOSITORY_OPEN_NO_SEARCH, nullptr);
                    }, scanIndex, depth);
                result.push_back(std::move(info));
            }
            std::sort(result.begin(), result.end(),
                [](const SubmoduleInfo& a, const SubmoduleInfo& b) { return a.name < b.name; });
            git_error_clear();
            return result;
        }
        Context context{repo, scanIndex, depth, &result};
        auto callback = [](git_submodule* sm, const char* name, void* payload) -> int {
            auto* ctx = static_cast<Context*>(payload);
            try {
                const char* subPath = git_submodule_path(sm);
                SubmoduleInfo info;
                info.name = subPath ? subPath : (name ? name : "");
                if (info.name.empty())
                    return 0;
                info.path = (fs::path(git_repository_workdir(ctx->repo)) / info.name).lexically_normal();
                std::error_code ec;
                info.key = submoduleKey(info.path);
                info.missing = !fs::exists(info.path, ec);
                info.initialized = !info.missing && fs::exists(info.path / ".git", ec);
                if (info.initialized)
                    readSubmoduleCached(info, [&](git_repository** r) { return git_submodule_open(r, sm); }, ctx->scanIndex,
                        ctx->depth);
                ctx->out->push_back(std::move(info));
            } catch (...) {
            }
            return 0;
        };
        git_submodule_foreach(repo, callback, &context); // on failure the list stays partial
    } catch (...) {
    }
    std::sort(result.begin(), result.end(),
        [](const SubmoduleInfo& a, const SubmoduleInfo& b) { return a.name < b.name; });
    git_error_clear();
    return result;
}

} // namespace ggui::core
