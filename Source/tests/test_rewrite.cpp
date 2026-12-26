// In-memory rewrites (§4.3, §5 R1/R2, §8.4 rewrite invariants).
#include "panels/HistoryPanel.hpp"
#include "shell/App.hpp"
#include "shell/Dialogs.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"

#include <libgg/Git2.hpp>
#include <libgg/Journal.hpp>
#include <libgg/Rewrite.hpp>

#include <algorithm>
#include <fstream>
#include <sstream>

namespace ggtest {

namespace {

// Refs (with symbolic HEAD), index and working tree status: what a failed rewrite must keep.
std::string everything(Scenario& s, const fs::path& repo)
{
    std::string state = s.gitOut(repo, {"for-each-ref", "--format=%(refname) %(objectname)"});
    auto head = s.gitMayFail(repo, {"symbolic-ref", "-q", "HEAD"});
    state += "\nHEAD " + (head.ok() ? gg::trim(head.out) : s.head(repo));
    state += "\n" + s.gitOut(repo, {"ls-files", "-s"}) + "\n" + s.statusPorcelain(repo);
    return state;
}

std::string info(Scenario& s, const fs::path& repo, const std::string& rev, const char* format)
{
    return s.gitOut(repo, {"log", "-1", std::string("--format=") + format, rev});
}

void selectCommit(Scenario& s, const std::string& hex)
{
    s.ctx->ItemClick(("//History/**/###row_" + hex).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
}

// Main is A-B-C; topic is B-D-E; side is D-S; mid is on D. HEAD ends on main.
struct ForkRepo {
    fs::path path;
    std::string c, d, e, s;
};

ForkRepo makeFork(Scenario& s)
{
    ForkRepo r;
    r.path = s.fixture(Recipe::Linear);
    r.c = s.revParse(r.path, "main");
    s.git(r.path, {"checkout", "-q", "-b", "topic", "main~1"});
    s.commitFile(r.path, "d.txt", "d\n", "D");
    r.d = s.head(r.path);
    s.git(r.path, {"branch", "mid", r.d});
    s.commitFile(r.path, "e.txt", "e\n", "E");
    r.e = s.head(r.path);
    s.git(r.path, {"checkout", "-q", "-b", "side", r.d});
    s.commitFile(r.path, "s.txt", "s\n", "S");
    r.s = s.head(r.path);
    s.git(r.path, {"checkout", "-q", "main"});
    return r;
}

// Starts the action and waits until the worker has finished.
void rebaseTip(Scenario& s, const std::string& tip, const std::string& dest)
{
    s.session()->actions().rebaseTipOnto(tip, dest);
    // Best effort: a fast action may finish before the poll sees it busy.
    s.waitUntil([&] { return !s.session()->actions().busy().empty(); }, 1.0f);
    GG_REQUIRE(s.waitUntil([&] { return s.session()->actions().busy().empty(); }));
    s.settle();
}

// The parent ids of a revision, in order.
std::vector<std::string> parentIds(Scenario& s, const fs::path& repo, const std::string& rev)
{
    std::istringstream in(gg::trim(s.gitOut(repo, {"rev-list", "--parents", "-n", "1", rev})));
    std::vector<std::string> ids;
    std::string word;
    while (in >> word)
        ids.push_back(word);
    if (!ids.empty())
        ids.erase(ids.begin());
    return ids;
}

bool hasFile(Scenario& s, const fs::path& repo, const std::string& rev, const std::string& file)
{
    const auto files = gg::splitLines(s.gitOut(repo, {"ls-tree", "-r", "--name-only", rev}));
    return std::find(files.begin(), files.end(), file) != files.end();
}

// A reference-transaction hook: after the first committed transaction it holds .git/index.lock, so
// the step that follows the ref update fails. With `refuseRollback` it then refuses every later one.
void lockIndexAfterRefs(Scenario& s, const fs::path& repo, bool refuseRollback)
{
    const std::string git = (repo / ".git").generic_string();
    std::string body = "#!/bin/sh\n";
    if (refuseRollback)
        body += "[ \"$1\" = prepared ] && [ -e \"" + git + "/fwd\" ] && { echo 'rollback refused' >&2; exit 1; }\n";
    body += "[ \"$1\" = committed ] && [ ! -e \"" + git + "/fwd\" ] && { : > \"" + git + "/fwd\"; : > \"" + git + "/index.lock\"; }\nexit 0\n";
    s.write(repo, ".git/hooks/reference-transaction", body);
    fs::permissions(repo / ".git" / "hooks" / "reference-transaction", fs::perms::owner_all, fs::perm_options::add);
}

// Applies a reword of HEAD~2 (HEAD moves). Returns whether apply succeeded.
bool applyReword(Scenario& s, const fs::path& repo, bool keepWorktree, std::string& error)
{
    gg::git2::Repository r = gg::git2::openRepository(repo);
    const std::string target = s.revParse(repo, "HEAD~2");
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {target});
    for (auto& step : plan.steps)
        if (step.source == target) {
            step.message = "Reworded\n";
            if (keepWorktree) // the index step only runs for a path that HEAD changes
                step.setFiles.emplace_back("added.txt", "added\n");
        }
    plan.reflogMessage = "test: reword";
    plan.keepWorktree = keepWorktree;
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    return result.ok && result.changed() && rewriter.apply(plan, result, error, gg::CancelToken());
}

} // namespace

GG_TEST("rewrite", "reword a commit in the middle: descendants rebased, the rest untouched, one Undo")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "old", "HEAD~3"});   // an ancestor: never moves
    s.git(repo, {"branch", "mid", "HEAD~1"});   // a descendant of the reworded commit: moves
    // post-rewrite receives the old → new mapping.
    const fs::path mapLog = s.path("post-rewrite.log");
    s.write(repo / ".git" / "hooks", "post-rewrite", "#!/bin/sh\necho \"$1\" > '" + mapLog.string() + "'\ncat >> '" + mapLog.string() + "'\n");
    fs::permissions(repo / ".git" / "hooks" / "post-rewrite", fs::perms::owner_all);
    const std::string target = s.revParse(repo, "HEAD~2");
    const std::string ancestor = s.revParse(repo, "HEAD~3");
    const std::string tipTree = s.revParse(repo, "HEAD^{tree}");
    const std::string before = everything(s, repo);
    GG_REQUIRE(s.openRepository(repo));
    selectCommit(s, target);
    s.setText("//Change information/##message", "Reworded in the middle\n\nWith a body.");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "HEAD~2", "%B") == "Reworded in the middle\n\nWith a body."; }));
    s.settle();
    // Ancestors and unrelated refs keep their ids; descendants are rebased with the same trees.
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~3"), ancestor);
    GG_CHECK_STR_EQ(s.revParse(repo, "old"), ancestor);
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD^{tree}"), tipTree);
    GG_CHECK_STR_EQ(s.revParse(repo, "mid"), s.revParse(repo, "HEAD~1"));
    GG_CHECK_STR_EQ(s.gitOut(repo, {"branch", "--show-current"}), "main");
    GG_CHECK(s.statusPorcelain(repo).empty());
    GG_CHECK_STR_EQ(info(s, repo, "HEAD~1", "%an"), "Test User");
    // post-rewrite ran with "amend" and three mapped commits.
    const auto lines = gg::splitLines(s.read(mapLog.parent_path(), mapLog.filename().string()));
    GG_REQUIRE(!lines.empty());
    GG_CHECK_STR_EQ(lines[0], "amend");
    GG_CHECK(s.read(mapLog.parent_path(), mapLog.filename().string()).find(target + " ") != std::string::npos);
    // One journal operation, recording the rewrites; one Undo restores everything.
    gg::journal::Journal journal{repo / ".git"};
    std::string error;
    const auto ops = journal.read(&error);
    GG_REQUIRE(!ops.empty());
    GG_CHECK(ops.back().label.rfind("reword", 0) == 0);
    GG_CHECK_EQ(ops.back().rewrites.size(), static_cast<size_t>(3));
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return everything(s, repo) == before; }));
}

GG_TEST("rewrite", "edit the author of any commit")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string target = s.revParse(repo, "HEAD~1");
    const std::string when = info(s, repo, target, "%at");
    GG_REQUIRE(s.openRepository(repo));
    selectCommit(s, target);
    s.contextMenu("//Change information/**/###author", "Edit author...");
    GG_REQUIRE(s.dialogOpen("Edit author"));
    s.dialogText("Edit author", "name", "Someone Else");
    s.dialogText("Edit author", "email", "someone@example.com");
    s.dialogButton("Edit author", "Save");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "HEAD~1", "%an <%ae>") == "Someone Else <someone@example.com>"; }));
    s.settle();
    GG_CHECK_STR_EQ(info(s, repo, "HEAD~1", "%at"), when);  // the author date is kept
    GG_CHECK_STR_EQ(info(s, repo, "HEAD", "%an"), "Test User");
}

GG_TEST("rewrite", "published history asks first; a locked ref leaves everything untouched")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string published = s.revParse(repo, "origin/main~1");
    const std::string before = everything(s, repo);
    GG_REQUIRE(s.openRepository(repo));
    s.expandMerge(s.head(repo));
    selectCommit(s, published);
    s.setText("//Change information/##message", "Rewrite what is on the remote");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(everything(s, repo), before);
    // Confirmed, but main is locked: nothing may change.
    const fs::path lock = repo / ".git" / "refs" / "heads" / "main.lock";
    std::ofstream(lock) << "";
    selectCommit(s, published);
    s.setText("//Change information/##message", "Rewrite what is on the remote");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.dismissError());
    fs::remove(lock);
    GG_CHECK_STR_EQ(everything(s, repo), before);
    // Without the lock it goes through; remote-tracking refs never move.
    const std::string remote = s.revParse(repo, "origin/main");
    selectCommit(s, published);
    s.setText("//Change information/##message", "Rewrite what is on the remote");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "HEAD~1", "%s") == "Rewrite what is on the remote"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(repo, "origin/main"), remote);
}

GG_TEST("rewrite", "Ctrl+Z after a failed rewrite changes no ref, no index entry and no file")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string published = s.revParse(repo, "origin/main~1");
    s.write(repo, "dirty-untracked.txt", "untracked\n");
    const std::string before = everything(s, repo);
    GG_REQUIRE(s.openRepository(repo));
    s.expandMerge(s.head(repo));
    const fs::path lock = repo / ".git" / "refs" / "heads" / "main.lock";
    std::ofstream(lock) << "";
    selectCommit(s, published);
    s.setText("//Change information/##message", "Rewrite what is on the remote");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.dismissError());
    fs::remove(lock);
    GG_REQUIRE(s.waitIdle());
    GG_CHECK_STR_EQ(everything(s, repo), before);
    // The History click takes the keyboard focus off the message field, so Ctrl+Z reaches the app Undo.
    ctx->ItemClick(("//History/**/###row_" + published).c_str());
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    s.settle();
    // The failed rewrite left no restorable operation: Undo refuses, so a lost key press cannot pass.
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("Nothing to undo") != std::string::npos);
    GG_CHECK_STR_EQ(everything(s, repo), before);
    GG_CHECK_STR_EQ(s.read(repo, "dirty-untracked.txt"), "untracked\n");
    GG_CHECK(s.fsck(repo));
}

GG_TEST("rewrite", "the published flags of a mixed range: pushed commits are flagged, a local one is not")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    gg::git2::Repository r = gg::git2::openRepository(repo);
    const std::string o2 = s.revParse(repo, "HEAD~2");
    const std::string o3 = s.revParse(repo, "HEAD~1");
    const std::string local = s.revParse(repo, "HEAD");
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {o2});
    for (auto& step : plan.steps)
        if (step.source == o2)
            step.message = "Reworded\n";
    gg::rewrite::Rewriter rewriter(repo);
    const gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok);
    GG_CHECK_EQ(result.published.size(), static_cast<size_t>(2));
    const auto flagged = [&](const std::string& id) {
        return std::find(result.published.begin(), result.published.end(), id) != result.published.end();
    };
    GG_CHECK(flagged(o2));
    GG_CHECK(flagged(o3));
    GG_CHECK(!flagged(local));
}

GG_TEST("rewrite", "a confirmed rewrite uses the computed preview when nothing changed: one compute")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string published = s.revParse(repo, "origin/main~1");
    const std::string remote = s.revParse(repo, "origin/main");
    const std::string tipTree = s.revParse(repo, "HEAD^{tree}");
    GG_REQUIRE(s.openRepository(repo));
    selectCommit(s, published);
    const std::uint64_t before = gg::rewrite::computeCount();
    s.setText("//Change information/##message", "Reworded once");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    GG_CHECK_EQ(gg::rewrite::computeCount(), before + 1);
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "HEAD~1", "%s") == "Reworded once"; }));
    s.settle();
    GG_CHECK_EQ(gg::rewrite::computeCount(), before + 1); // the apply job did not compute again
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD^{tree}"), tipTree);
    GG_CHECK_STR_EQ(s.revParse(repo, "origin/main"), remote);
    GG_CHECK(s.statusPorcelain(repo).empty());
    GG_CHECK(s.fsck(repo));
}

GG_TEST("rewrite", "a ref that moves while the rewrite asks: the rewrite is computed again on the new history")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string published = s.revParse(repo, "origin/main~1");
    GG_REQUIRE(s.openRepository(repo));
    // main moves (a new commit) while the dialog is open.
    selectCommit(s, published);
    std::uint64_t before = gg::rewrite::computeCount();
    s.setText("//Change information/##message", "Reworded after a commit");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.git(repo, {"commit", "--allow-empty", "-q", "-m", "Made while deciding"});
    const std::string made = s.head(repo);
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "HEAD~2", "%s") == "Reworded after a commit"; }));
    s.settle();
    GG_CHECK_EQ(gg::rewrite::computeCount(), before + 2);
    GG_CHECK_STR_EQ(info(s, repo, "HEAD", "%s"), "Made while deciding"); // rebased, not lost
    GG_CHECK(s.head(repo) != made);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"branch", "--show-current"}), "main");
    GG_CHECK(s.fsck(repo));
    // HEAD goes to another branch while the dialog is open: computed again, that branch is not touched.
    const std::string tip = s.head(repo);
    const std::string target = s.revParse(repo, "origin/main~2"); // published, an ancestor of main
    const std::string root = s.revParse(repo, "origin/main~3");
    selectCommit(s, target);
    before = gg::rewrite::computeCount();
    s.setText("//Change information/##message", "Reworded after a checkout");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.git(repo, {"checkout", "-q", "-b", "other", root});
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "main~3", "%s") == "Reworded after a checkout"; }));
    s.settle();
    GG_CHECK_EQ(gg::rewrite::computeCount(), before + 2);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"branch", "--show-current"}), "other");
    GG_CHECK_STR_EQ(s.head(repo), root);
    GG_CHECK(s.statusPorcelain(repo).empty());
    GG_CHECK(s.revParse(repo, "main") != tip);
    GG_CHECK_STR_EQ(info(s, repo, "main", "%s"), "Made while deciding");
    GG_CHECK(s.fsck(repo));
}

} // namespace ggtest

namespace ggtest {

GG_TEST("rewrite", "pre-rebase can veto a rebase; post-checkout runs when HEAD moves")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    // dest diverges from HEAD~3, so HEAD's 3 own commits have a new base.
    s.git(repo, {"switch", "-q", "-c", "dest", "HEAD~3"});
    s.commitFile(repo, "dest.txt", "d\n", "dest commit");
    s.git(repo, {"switch", "-q", "-"});
    const fs::path hooks = repo / ".git" / "hooks";
    s.write(hooks, "pre-rebase", "#!/bin/sh\necho \"pre-rebase says no to $1\" >&2\nexit 1\n");
    fs::permissions(hooks / "pre-rebase", fs::perms::owner_all);
    const fs::path checkoutLog = s.path("post-checkout.log");
    s.write(hooks, "post-checkout", "#!/bin/sh\necho \"$1 $2 $3\" > '" + checkoutLog.string() + "'\n");
    fs::permissions(hooks / "post-checkout", fs::perms::owner_all);
    const std::string before = everything(s, repo);
    const std::string tip = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->history().row(ggui::core::Oid::fromHex(tip)) != nullptr; }));
    s.contextMenu(("//History/**/###row_" + tip).c_str(), "Rebase onto...");
    GG_REQUIRE(s.dialogOpen("Rebase onto"));
    s.dialogText("Rebase onto", "destination", "dest");
    s.dialogButton("Rebase onto", "Rebase");
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("pre-rebase says no") != std::string::npos);
    GG_CHECK_STR_EQ(everything(s, repo), before);
    GG_CHECK(!fs::exists(checkoutLog));
    // Without the veto: the rebase happens and post-checkout reports old → new HEAD.
    fs::remove(hooks / "pre-rebase");
    s.contextMenu(("//History/**/###row_" + tip).c_str(), "Rebase onto...");
    GG_REQUIRE(s.dialogOpen("Rebase onto"));
    s.dialogText("Rebase onto", "destination", "dest");
    s.dialogButton("Rebase onto", "Rebase");
    GG_CHECK(s.waitUntil([&] { return s.revParse(repo, "HEAD~3") == s.revParse(repo, "dest"); }));
    s.settle();
    GG_CHECK_STR_EQ(s.read(checkoutLog.parent_path(), checkoutLog.filename().string()), tip + " " + s.head(repo) + " 1\n");
}

GG_TEST("rewrite", "in a linked worktree: its own branch follows quietly, the main worktree's branch asks first")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "wtb", "HEAD~1"});
    const fs::path wt = s.root() / "linked";
    s.git(repo, {"worktree", "add", "-q", wt.string(), "wtb"});
    s.track(wt);
    const std::string target = s.revParse(repo, "HEAD~3"); // reachable from main and wtb
    GG_REQUIRE(s.openRepository(wt));
    selectCommit(s, target);
    s.setText("//Change information/##message", "Reworded from the linked worktree");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Rebase all descendants");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    const ggui::Form* f = s.app.dialogs().current();
    GG_REQUIRE(f != nullptr);
    GG_CHECK(f->message.find("main is checked out in another worktree") != std::string::npos);
    GG_CHECK(f->message.find("wtb is checked out") == std::string::npos);
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return info(s, wt, "HEAD~2", "%s") == "Reworded from the linked worktree"; }));
    s.settle();
    GG_CHECK_STR_EQ(info(s, repo, "main~3", "%s"), "Reworded from the linked worktree");
    GG_CHECK_STR_EQ(s.gitOut(wt, {"branch", "--show-current"}), "wtb");
    GG_CHECK(s.statusPorcelain(wt).empty());
    s.git(repo, {"worktree", "remove", "--force", wt.string()});
}

GG_TEST("rewrite", "in a bare repository, and at the root: reword, drop the root commit")
{
    // Bare: the branch moves, nothing needs a working tree.
    const fs::path bare = s.fixture(Recipe::Bare);
    const std::string target = s.revParse(bare, "HEAD~1");
    GG_REQUIRE(s.openRepository(bare));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->history().row(ggui::core::Oid::fromHex(target)) != nullptr; }));
    selectCommit(s, target);
    s.setText("//Change information/##message", "Reworded in a bare repository");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return info(s, bare, "HEAD~1", "%s") == "Reworded in a bare repository"; }));
    s.settle();
    GG_CHECK(s.fsck(bare));

    // The root commit: reworded (its descendants follow), then dropped (they become roots' children).
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string root = s.revParse(repo, "HEAD~4");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->history().row(ggui::core::Oid::fromHex(root)) != nullptr; }));
    selectCommit(s, root);
    s.setText("//Change information/##message", "Reworded root");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return info(s, repo, "HEAD~4", "%s") == "Reworded root"; }));
    s.settle();
    const std::string newRoot = s.revParse(repo, "HEAD~4");
    const std::string second = s.revParse(repo, "HEAD~3");
    const std::string tip = s.head(repo);
    GG_REQUIRE(s.waitUntil([&] { return s.session()->history().row(ggui::core::Oid::fromHex(newRoot)) != nullptr; }));
    ctx->ItemClick(("//History/**/###row_" + newRoot).c_str());
    ctx->KeyPress(ImGuiKey_D);
    GG_REQUIRE(s.dialogOpen("Discard commit"));
    s.dialogButton("Discard commit", "Discard");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != tip; }));
    s.settle();
    GG_CHECK_STR_EQ(gg::trim(s.gitOut(repo, {"rev-list", "--count", "HEAD"})), "4");
    GG_CHECK(s.gitOut(repo, {"rev-list", "--max-parents=0", "HEAD"}) != second); // the old second commit, re-rooted
    GG_CHECK_STR_EQ(info(s, repo, "HEAD~3", "%s"), info(s, repo, second, "%s"));
    GG_CHECK(s.gitMayFail(repo, {"rev-parse", "-q", "--verify", "HEAD~4"}).out.empty());
}

GG_TEST("rewrite", "rangeToMove: dest..tip oldest first on a line, a fork, a merge, a detached tip and empty ranges")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::git2::Repository r = gg::git2::openRepository(repo);
    using Ids = std::vector<std::string>;
    const auto range = [&](const std::string& tip, const std::string& dest) {
        return gg::rewrite::rangeToMove(r.get(), tip, dest);
    };
    const auto at = [&](const std::string& rev) { return s.revParse(repo, rev); };
    // Linear: A-B-C are the last three commits of main.
    const std::string a = at("main~2");
    const std::string b = at("main~1");
    const std::string c = at("main");
    GG_CHECK(range(c, a) == (Ids{b, c}));
    // Fork: topic is B-D-E next to main's B-C.
    s.git(repo, {"checkout", "-q", "-b", "topic", b});
    s.commitFile(repo, "d.txt", "d\n", "D");
    const std::string d = s.head(repo);
    s.commitFile(repo, "e.txt", "e\n", "E");
    const std::string e = s.head(repo);
    GG_CHECK(range(e, c) == (Ids{d, e}));
    GG_CHECK(range(d, c) == (Ids{d}));
    GG_CHECK(range(e, a) == (Ids{b, d, e}));
    // Empty: the destination contains the tip, or is the tip.
    GG_CHECK(range(a, c).empty());
    GG_CHECK(range(d, e).empty());
    GG_CHECK(range(e, e).empty());
    // Merge: M merges the side F (from B) into main; parents come before children.
    s.git(repo, {"checkout", "-q", "-b", "side", b});
    s.commitFile(repo, "f.txt", "f\n", "F");
    const std::string f = s.head(repo);
    s.git(repo, {"checkout", "-q", "main"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "M", "side"});
    const std::string m = s.head(repo);
    const Ids viaMerge = range(m, a);
    GG_REQUIRE(viaMerge.size() == 4u);
    GG_CHECK(std::find(viaMerge.begin(), viaMerge.end(), b) == viaMerge.begin());
    GG_CHECK(viaMerge.back() == m);
    GG_CHECK(std::find(viaMerge.begin(), viaMerge.end(), c) != viaMerge.end());
    GG_CHECK(std::find(viaMerge.begin(), viaMerge.end(), f) != viaMerge.end());
    GG_CHECK(range(m, c) == (Ids{f, m})); // the side F is not reachable from C
    // A detached tip with no ref on it.
    s.git(repo, {"checkout", "-q", "--detach", c});
    s.commitFile(repo, "g.txt", "g\n", "G");
    const std::string g = s.head(repo);
    s.commitFile(repo, "h.txt", "h\n", "H");
    const std::string h = s.head(repo);
    GG_CHECK(range(h, e) == (Ids{c, g, h}));
    GG_CHECK(range(h, c) == (Ids{g, h}));
}

GG_TEST("rewrite", "descendants: a commit between two non-adjacent changed commits is included")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string base = s.revParse(repo, "main");
    s.git(repo, {"checkout", "-q", "-b", "x", base});
    s.commitFile(repo, "x.txt", "x\n", "X");
    s.git(repo, {"checkout", "-q", "-b", "line", base});
    s.commitFile(repo, "c2.txt", "c2\n", "C2");
    const std::string c2 = s.head(repo);
    s.commitFile(repo, "p.txt", "p\n", "P");
    const std::string p = s.head(repo);
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "C1", "x"});
    const std::string c1 = s.head(repo);
    gg::git2::Repository r = gg::git2::openRepository(repo);
    using Ids = std::vector<std::string>;
    GG_CHECK(gg::rewrite::descendants(r.get(), {c2, c1}) == (Ids{c2, p, c1}));
}

GG_TEST("rewrite", "rebase tip onto: the commits from the divergence point move, other branches on them restack")
{
    const ForkRepo r = makeFork(s);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "topic", "main");
    GG_CHECK_STR_EQ(s.revParse(r.path, "main"), r.c);
    GG_CHECK_STR_EQ(s.revParse(r.path, "topic~2"), r.c);
    GG_CHECK_STR_EQ(info(s, r.path, "topic~1", "%s"), "D");
    GG_CHECK_STR_EQ(info(s, r.path, "topic", "%s"), "E");
    GG_CHECK(s.revParse(r.path, "topic~1") != r.d);
    GG_CHECK_STR_EQ(s.revParse(r.path, "mid"), s.revParse(r.path, "topic~1"));
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~1"), s.revParse(r.path, "topic~1"));
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~2"), r.c);
    GG_CHECK_STR_EQ(info(s, r.path, "side", "%s"), "S");
    GG_CHECK(s.revParse(r.path, "side") != r.s);
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"branch", "--show-current"}), "main");
    GG_CHECK(s.statusPorcelain(r.path).empty());
}

GG_TEST("rewrite", "rebase tip onto: a tip in the middle of a branch moves, its children restack")
{
    const ForkRepo r = makeFork(s);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, r.d, "main");
    const std::string d2 = s.revParse(r.path, "mid");
    GG_CHECK(d2 != r.d);
    GG_CHECK_STR_EQ(s.revParse(r.path, d2 + "^"), r.c);
    GG_CHECK_STR_EQ(s.revParse(r.path, "topic~1"), d2);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~1"), d2);
    GG_CHECK_STR_EQ(info(s, r.path, "topic", "%s"), "E");
    GG_CHECK_STR_EQ(info(s, r.path, "side", "%s"), "S");
    GG_CHECK(s.revParse(r.path, "topic") != r.e);
    GG_CHECK(s.revParse(r.path, "side") != r.s);
    GG_CHECK_STR_EQ(s.revParse(r.path, "main"), r.c);
}

GG_TEST("rewrite", "rebase tip onto: a branch that is not checked out leaves the working tree and HEAD alone")
{
    const ForkRepo r = makeFork(s);
    const auto tracked = gg::splitLines(s.gitOut(r.path, {"ls-files"}));
    GG_REQUIRE(!tracked.empty());
    const std::string file = tracked[0];
    s.write(r.path, file, "unstaged change\n");
    const std::string head = s.head(r.path);
    const std::string status = s.statusPorcelain(r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "topic", "main");
    GG_CHECK_STR_EQ(s.revParse(r.path, "topic~2"), r.c);
    GG_CHECK_STR_EQ(s.head(r.path), head);
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"branch", "--show-current"}), "main");
    GG_CHECK_STR_EQ(s.read(r.path, file), "unstaged change\n");
    GG_CHECK_STR_EQ(s.statusPorcelain(r.path), status);
}

GG_TEST("rewrite", "rebase tip onto: refuses a branch that is checked out in a different worktree")
{
    const ForkRepo r = makeFork(s);
    const fs::path wt = s.root() / "linked";
    s.git(r.path, {"worktree", "add", "-q", wt.string(), "topic"});
    s.track(wt);
    const std::string before = everything(s, r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "topic", "main");
    GG_CHECK(s.app.errorMessage().find("is checked out in the worktree") != std::string::npos);
    GG_CHECK(everything(s, r.path) == before);
    GG_CHECK_STR_EQ(s.revParse(r.path, "topic"), r.e);
    s.git(r.path, {"worktree", "remove", "--force", wt.string()});
}

GG_TEST("rewrite", "rebase tip onto: the full ref name of a branch that is checked out in a different worktree is refused too")
{
    const ForkRepo r = makeFork(s);
    const fs::path wt = s.root() / "linked";
    s.git(r.path, {"worktree", "add", "-q", wt.string(), "topic"});
    s.track(wt);
    const std::string before = everything(s, r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "refs/heads/topic", "main");
    GG_CHECK(s.app.errorMessage().find("topic is checked out in the worktree") != std::string::npos);
    GG_CHECK(everything(s, r.path) == before);
    s.git(r.path, {"worktree", "remove", "--force", wt.string()});
}

GG_TEST("rewrite", "rebase tip onto: the working tree follows when HEAD is on a restacked branch")
{
    const ForkRepo r = makeFork(s);
    s.git(r.path, {"checkout", "-q", "side"});
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "topic", "main");
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"branch", "--show-current"}), "side");
    GG_CHECK_STR_EQ(info(s, r.path, "side~1", "%s"), "D");
    GG_CHECK(s.revParse(r.path, "side~1") != r.d);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~2"), r.c);
    GG_CHECK_STR_EQ(s.read(r.path, "d.txt"), "d\n");
    GG_CHECK_STR_EQ(s.read(r.path, "s.txt"), "s\n");
    const auto fromC = gg::splitLines(s.gitOut(r.path, {"diff", "--name-only", "main~1", "main"}));
    GG_REQUIRE(!fromC.empty());
    GG_CHECK(fs::exists(r.path / fromC[0]));
    GG_CHECK(s.statusPorcelain(r.path).empty());
}

GG_TEST("rewrite", "rebase tip onto: refuses a tip that no local branch, HEAD or keep ref reaches")
{
    const ForkRepo r = makeFork(s);
    // A commit only a remote-tracking ref and a tag hold.
    const std::string lone = gg::trim(s.gitOut(r.path, {"commit-tree", "main^{tree}", "-p", "main~1", "-m", "Lone"}));
    s.git(r.path, {"update-ref", "refs/remotes/origin/lone", lone});
    s.git(r.path, {"tag", "lone-tag", lone});
    const std::string before = everything(s, r.path);
    GG_REQUIRE(s.openRepository(r.path));
    for (const char* name : {"origin/lone", "lone-tag", lone.c_str()}) {
        rebaseTip(s, name, "main");
        // A full commit id reads as its first 10 characters.
        const std::string shown = std::string(name).size() == 40 ? std::string(name).substr(0, 10) : std::string(name);
        GG_CHECK(s.app.errorMessage().find(shown + " is on no local branch") != std::string::npos);
        GG_CHECK(everything(s, r.path) == before);
        s.dismissError();
    }
}

GG_TEST("rewrite", "rebase tip onto: a branch behind the destination fast-forwards")
{
    const ForkRepo r = makeFork(s);
    const std::string refsBefore = s.gitOut(r.path, {"for-each-ref", "--format=%(refname) %(objectname)"});
    const std::string head = s.head(r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "mid", "topic");
    GG_CHECK_STR_EQ(s.revParse(r.path, "mid"), r.e);
    GG_CHECK_STR_EQ(s.revParse(r.path, "topic"), r.e);
    GG_CHECK_STR_EQ(s.revParse(r.path, "main"), r.c);
    GG_CHECK_STR_EQ(s.head(r.path), head);
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"branch", "--show-current"}), "main");
    GG_CHECK(s.statusPorcelain(r.path).empty());
    // No other ref changed: only mid differs from before.
    std::string expected = refsBefore;
    const std::string was = "refs/heads/mid " + r.d;
    const size_t at = expected.find(was);
    GG_REQUIRE(at != std::string::npos);
    expected.replace(at, was.size(), "refs/heads/mid " + r.e);
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"for-each-ref", "--format=%(refname) %(objectname)"}), expected);
}

GG_TEST("rewrite", "rebase tip onto: HEAD behind the destination fast-forwards with the working tree")
{
    const ForkRepo r = makeFork(s);
    s.git(r.path, {"checkout", "-q", "mid"});
    const std::string before = everything(s, r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "HEAD", "topic");
    GG_CHECK_STR_EQ(s.revParse(r.path, "mid"), r.e);
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"branch", "--show-current"}), "mid");
    GG_CHECK(fs::exists(r.path / "e.txt"));
    GG_CHECK(s.statusPorcelain(r.path).empty());
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return everything(s, r.path) == before; }));
    GG_CHECK_STR_EQ(s.revParse(r.path, "mid"), r.d);
    GG_CHECK(!fs::exists(r.path / "e.txt"));
}

GG_TEST("rewrite", "rebase tip onto: a detached HEAD behind the destination fast-forwards")
{
    const ForkRepo r = makeFork(s);
    s.git(r.path, {"checkout", "-q", "--detach", r.d});
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "HEAD", "topic");
    GG_CHECK_STR_EQ(s.gitOut(r.path, {"branch", "--show-current"}), "");
    GG_CHECK_STR_EQ(s.head(r.path), r.e);
    GG_CHECK(fs::exists(r.path / "e.txt"));
    GG_CHECK(s.statusPorcelain(r.path).empty());
    GG_CHECK_STR_EQ(s.revParse(r.path, "mid"), r.d);
    GG_CHECK_STR_EQ(s.revParse(r.path, "topic"), r.e);
}

GG_TEST("rewrite", "rebase tip onto: a tip on the destination, and a commit id behind it, are refused")
{
    const ForkRepo r = makeFork(s);
    const std::string before = everything(s, r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rebaseTip(s, "mid", "mid");
    GG_CHECK(s.app.errorMessage().find("mid is already on mid") != std::string::npos);
    GG_CHECK(everything(s, r.path) == before);
    s.dismissError();
    rebaseTip(s, r.d, "topic");
    GG_CHECK(s.app.errorMessage().find("topic already contains " + r.d.substr(0, 10)) != std::string::npos);
    GG_CHECK(everything(s, r.path) == before);
}

GG_TEST("rewrite", "rewrite: a merge step that makes no commit maps its source to the first parent")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"checkout", "-q", "-b", "x", "main"});
    s.commitFile(repo, "x.txt", "x\n", "X");
    const std::string x = s.head(repo);
    s.git(repo, {"checkout", "-q", "-b", "n", "x"});
    s.commitFile(repo, "n.txt", "n\n", "N");
    const std::string n = s.head(repo);
    s.git(repo, {"checkout", "-q", "-b", "onm", "main"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "M", "x"});
    const std::string m = s.head(repo);
    s.git(repo, {"checkout", "-q", "main"});
    const std::string branches = s.gitOut(repo, {"for-each-ref", "--format=%(refname) %(objectname)", "refs/heads"});
    gg::rewrite::Plan plan;
    gg::rewrite::Step step;
    step.kind = gg::rewrite::Step::Kind::Merge;
    step.gitMerge = true;
    step.source = m;
    step.sourceParents = false;
    step.parents = {"=" + n, "=" + x};
    plan.steps.push_back(step);
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok && result.unresolved.empty());
    std::string error;
    GG_REQUIRE(rewriter.apply(plan, result, error));
    GG_CHECK_STR_EQ(s.revParse(repo, "onm"), n);
    GG_CHECK(s.gitOut(repo, {"for-each-ref", "--format=%(refname) %(objectname)", "refs/heads"}).find("refs/heads/onm " + n) != std::string::npos);
    GG_CHECK(branches.find("refs/heads/onm " + m) != std::string::npos);
}

GG_TEST("rewrite", "rebase tip onto: a merge inside the set keeps its two parents")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string c = s.revParse(repo, "main");
    s.git(repo, {"checkout", "-q", "-b", "topic", "main~1"});
    s.commitFile(repo, "d.txt", "d\n", "D");
    s.git(repo, {"checkout", "-q", "-b", "feat", "main~1"});
    s.commitFile(repo, "f.txt", "f\n", "F");
    s.git(repo, {"checkout", "-q", "topic"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "M", "feat"});
    s.git(repo, {"checkout", "-q", "main"});
    GG_REQUIRE(s.openRepository(repo));
    rebaseTip(s, "topic", "main");
    const auto merge = parentIds(s, repo, "topic");
    GG_REQUIRE(merge.size() == 2);
    GG_CHECK_STR_EQ(info(s, repo, merge[0], "%s"), "D");
    GG_CHECK_STR_EQ(info(s, repo, merge[1], "%s"), "F");
    GG_CHECK_STR_EQ(parentIds(s, repo, merge[0]).at(0), c);
    GG_CHECK_STR_EQ(parentIds(s, repo, merge[1]).at(0), c);
    for (const auto& file : gg::splitLines(s.gitOut(repo, {"ls-tree", "-r", "--name-only", "main"})))
        GG_CHECK(hasFile(s, repo, "topic", file));
    for (const char* file : {"d.txt", "f.txt"})
        GG_CHECK(hasFile(s, repo, "topic", file));
}

GG_TEST("rewrite", "rebase tip onto: a merge of a commit that the destination contains makes no commit")
{
    // topic is B-D-M-E where M merges lib (L, from A); dest is C plus a merge of lib.
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "lib", "main~2"});
    s.git(repo, {"checkout", "-q", "lib"});
    s.commitFile(repo, "l.txt", "l\n", "L");
    s.git(repo, {"checkout", "-q", "-b", "dest", "main"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "X", "lib"});
    const std::string dest = s.head(repo);
    s.git(repo, {"checkout", "-q", "-b", "topic", "main~1"});
    s.commitFile(repo, "d.txt", "d\n", "D");
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "M", "lib"});
    s.commitFile(repo, "e.txt", "e\n", "E");
    s.git(repo, {"checkout", "-q", "main"});
    GG_REQUIRE(s.openRepository(repo));
    rebaseTip(s, "topic", "dest");
    GG_CHECK_STR_EQ(s.revParse(repo, "dest"), dest);
    GG_CHECK_STR_EQ(info(s, repo, "topic", "%s"), "E");
    // M's first parent D is in the set and the destination already holds L: no merge is left.
    GG_CHECK(s.gitOut(repo, {"rev-list", "--merges", "dest..topic"}).empty());
    GG_CHECK_STR_EQ(info(s, repo, "topic~1", "%s"), "D");
    GG_CHECK_STR_EQ(s.revParse(repo, "topic~2"), dest);
    for (const char* file : {"d.txt", "e.txt", "l.txt"})
        GG_CHECK(hasFile(s, repo, "topic", file));
    for (const auto& file : gg::splitLines(s.gitOut(repo, {"ls-tree", "-r", "--name-only", "dest"})))
        GG_CHECK(hasFile(s, repo, "topic", file));
}

namespace {

// Topic is B-D-E-M-G, where M merges main (C) into topic; main then gets F. HEAD ends on main.
struct MergedFork {
    ForkRepo fork;
    std::string m, f;
};

MergedFork makeMergedFork(Scenario& s)
{
    MergedFork r;
    r.fork = makeFork(s);
    const fs::path& repo = r.fork.path;
    s.git(repo, {"checkout", "-q", "topic"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "M", "main"});
    r.m = s.head(repo);
    s.commitFile(repo, "g.txt", "g\n", "G");
    s.git(repo, {"checkout", "-q", "main"});
    s.commitFile(repo, "f.txt", "f\n", "F");
    r.f = s.head(repo);
    return r;
}

} // namespace

GG_TEST("rewrite", "rebase tip onto: a merge of the destination line into the tip makes no commit")
{
    const MergedFork r = makeMergedFork(s);
    const fs::path repo = r.fork.path;
    GG_REQUIRE(s.openRepository(repo));
    rebaseTip(s, "topic", "main");
    GG_CHECK(s.gitOut(repo, {"rev-list", "--merges", "main..topic"}).empty());
    GG_CHECK_STR_EQ(s.gitOut(repo, {"log", "--reverse", "--format=%s", "main..topic"}), "D\nE\nG");
    GG_CHECK_STR_EQ(s.revParse(repo, "topic~3"), r.f);
    GG_CHECK_STR_EQ(s.revParse(repo, "mid"), s.revParse(repo, "topic~2"));
    for (const auto& file : gg::splitLines(s.gitOut(repo, {"ls-tree", "-r", "--name-only", "main"})))
        GG_CHECK(hasFile(s, repo, "topic", file));
    for (const char* file : {"d.txt", "e.txt", "g.txt"})
        GG_CHECK(hasFile(s, repo, "topic", file));
}

GG_TEST("rewrite", "rebase tip onto: a branch and HEAD on such a merge move to the commit that replaces it")
{
    const MergedFork r = makeMergedFork(s);
    const fs::path repo = r.fork.path;
    s.git(repo, {"branch", "onm", r.m});
    s.git(repo, {"checkout", "-q", "--detach", r.m});
    GG_REQUIRE(s.openRepository(repo));
    rebaseTip(s, "topic", "main");
    const std::string e2 = s.revParse(repo, "topic~1");
    GG_CHECK_STR_EQ(info(s, repo, e2, "%s"), "E");
    GG_CHECK_STR_EQ(s.revParse(repo, "onm"), e2);
    GG_CHECK_STR_EQ(s.head(repo), e2);
    GG_CHECK(s.statusPorcelain(repo).empty());
}

GG_TEST("rewrite", "rebase tip onto: a merge with its first parent outside the set stays a merge on the destination")
{
    // topic is the merge M of feat (S, from B) into B; main is A-B-C.
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string c = s.revParse(repo, "main");
    s.git(repo, {"checkout", "-q", "-b", "feat", "main~1"});
    s.commitFile(repo, "s.txt", "s\n", "S");
    s.git(repo, {"checkout", "-q", "-b", "topic", "main~1"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "M", "feat"});
    s.git(repo, {"checkout", "-q", "main"});
    GG_REQUIRE(s.openRepository(repo));
    rebaseTip(s, "topic", "main");
    const auto merge = parentIds(s, repo, "topic");
    GG_REQUIRE(merge.size() == 2);
    GG_CHECK_STR_EQ(merge[0], c);
    GG_CHECK_STR_EQ(info(s, repo, "topic", "%s"), "M");
    GG_CHECK_STR_EQ(info(s, repo, merge[1], "%s"), "S");
    GG_CHECK_STR_EQ(parentIds(s, repo, merge[1]).at(0), c);
    for (const auto& file : gg::splitLines(s.gitOut(repo, {"ls-tree", "-r", "--name-only", "main"})))
        GG_CHECK(hasFile(s, repo, "topic", file));
    GG_CHECK(hasFile(s, repo, "topic", "s.txt"));
}

// mode 0: the working tree step fails; 1: the rollback is refused too; 2: keepWorktree, the index step fails.
void applyFails(Scenario& s, int mode)
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string before = everything(s, repo);
    lockIndexAfterRefs(s, repo, mode == 1);
    std::string error;
    GG_CHECK(!applyReword(s, repo, mode == 2, error));
    GG_CHECK(!error.empty());
    GG_CHECK((error.find("refs not restored") != std::string::npos) == (mode == 1));
    fs::remove(repo / ".git" / "index.lock");
    fs::remove(repo / ".git" / "hooks" / "reference-transaction");
    if (mode == 1)
        GG_CHECK(s.revParse(repo, "main") != s.revParse(repo, "main@{1}")); // the refs stay moved
    else
        GG_CHECK_STR_EQ(everything(s, repo), before);
}

GG_TEST("rewrite", "apply: a failing working tree step rolls the refs back")
{
    applyFails(s, 0);
}

GG_TEST("rewrite", "apply: a failing rollback is reported as refs not restored")
{
    applyFails(s, 1);
}

GG_TEST("rewrite", "apply: a failing index step in keep-working-tree mode rolls the refs back")
{
    applyFails(s, 2);
}

GG_TEST("rewrite", "a cancel before the refs change leaves refs, index and working tree as they were")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string before = everything(s, repo);
    gg::git2::Repository r = gg::git2::openRepository(repo);
    const std::string target = s.revParse(repo, "HEAD~2");
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {target});
    for (auto& step : plan.steps)
        if (step.source == target)
            step.message = "Cancelled rewrite\n";
    plan.reflogMessage = "test: cancel";
    // A token that is cancelled before compute: no step runs.
    {
        gg::CancelToken token;
        token.cancel();
        gg::rewrite::Rewriter rewriter(repo);
        bool thrown = false;
        try {
            rewriter.compute(plan, token);
        } catch (const gg::Cancelled&) {
            thrown = true;
        }
        GG_CHECK(thrown);
    }
    // A token that is cancelled after compute: apply stops before it changes the refs.
    {
        gg::CancelToken token;
        gg::rewrite::Rewriter rewriter(repo);
        gg::rewrite::Result result = rewriter.compute(plan, token);
        GG_REQUIRE(result.ok && result.changed());
        token.cancel();
        std::string error;
        bool thrown = false;
        try {
            rewriter.apply(plan, result, error, token);
        } catch (const gg::Cancelled&) {
            thrown = true;
        }
        GG_CHECK(thrown);
    }
    GG_CHECK_STR_EQ(everything(s, repo), before);
    // The same plan without a cancel still applies.
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    std::string error;
    GG_REQUIRE(result.ok && rewriter.apply(plan, result, error, gg::CancelToken()));
    GG_CHECK(everything(s, repo) != before);
}

GG_TEST("rewrite", "rewrite: a pick packs only the objects it creates, not the whole tree of the new commit")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    for (int d = 0; d < 8; ++d)
        for (const char* sub : {"", "/sub"}) {
            const fs::path dir = repo / ("d" + std::to_string(d) + sub);
            fs::create_directories(dir);
            for (int f = 0; f < 5; ++f)
                std::ofstream(dir / ("f" + std::to_string(f) + ".txt")) << "file " << d << sub << " " << f << "\n";
        }
    s.git(repo, {"add", "-A"});
    s.git(repo, {"commit", "-q", "-m", "Tree"});
    s.git(repo, {"checkout", "-q", "-b", "side"});
    s.commitFile(repo, "d3/sub/f1.txt", "side\n", "Side");
    const std::string side = s.head(repo);
    s.git(repo, {"checkout", "-q", "main"});
    s.commitFile(repo, "d3/f0.txt", "main\n", "Main");
    const std::string head = s.head(repo);
    s.git(repo, {"repack", "-a", "-d", "-q"});
    auto packed = [&] {
        for (const auto& line : gg::splitLines(s.gitOut(repo, {"count-objects", "-v"})))
            if (line.rfind("in-pack: ", 0) == 0)
                return std::stoi(line.substr(9));
        return -1;
    };
    const int before = packed();
    GG_REQUIRE(before > 0);
    gg::rewrite::Plan plan;
    gg::rewrite::Step step;
    step.source = side;
    step.key = "pick0";
    step.forceNew = true;
    step.mapSource = false;
    step.sourceParents = false;
    step.parents = {"=" + head};
    step.message = "Side again\n";
    plan.steps.push_back(step);
    plan.refsToSteps["refs/heads/main"] = "pick0";
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    std::string error;
    GG_REQUIRE(result.ok && rewriter.apply(plan, result, error));
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "main:d3/sub/f1.txt"}), "side");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "main:d3/f0.txt"}), "main");
    // New: the commit, the root tree and d3 (d3/sub is the side commit's own tree).
    GG_CHECK(packed() - before == 3);
    GG_CHECK(s.gitOut(repo, {"fsck", "--no-dangling"}).find("missing") == std::string::npos);
}

// A-B-C on main, side is B-D, HEAD on main.
struct HeadPathRepo {
    fs::path path;
    std::string a, b, c, d;
};

HeadPathRepo makeHeadPath(Scenario& s)
{
    HeadPathRepo r;
    r.path = s.fixture(Recipe::Empty);
    s.commitFile(r.path, "a.txt", "a\n", "A");
    r.a = s.head(r.path);
    s.commitFile(r.path, "b.txt", "b\n", "B");
    r.b = s.head(r.path);
    s.commitFile(r.path, "c.txt", "c\n", "C");
    r.c = s.head(r.path);
    s.git(r.path, {"checkout", "-q", "-b", "side", r.b});
    s.commitFile(r.path, "d.txt", "d\n", "D");
    r.d = s.head(r.path);
    s.git(r.path, {"checkout", "-q", "main"});
    return r;
}

std::vector<std::string> sources(const gg::rewrite::Plan& plan)
{
    std::vector<std::string> out;
    for (const auto& step : plan.steps)
        out.push_back(step.source);
    return out;
}

GG_TEST("rewrite", "head path plan leaves out the steps off the HEAD path")
{
    HeadPathRepo r = makeHeadPath(s);
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    const auto plan = gg::rewrite::replayPlan(repo.get(), {r.a});
    GG_REQUIRE(plan.steps.size() == 4);
    const auto cut = gg::rewrite::headPathPlan(repo.get(), plan);
    GG_REQUIRE(cut.has_value());
    GG_CHECK_EQ(cut->leftOut, size_t(1));
    GG_CHECK(cut->branches == std::vector<std::string>{"refs/heads/side"});
    GG_CHECK(sources(cut->plan) == (std::vector<std::string>{r.a, r.b, r.c}));
}

GG_TEST("rewrite", "head path plan gives nothing when every step is on the path")
{
    HeadPathRepo r = makeHeadPath(s);
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    const auto plan = gg::rewrite::replayPlan(repo.get(), {r.c});
    GG_REQUIRE(!plan.steps.empty()); // an empty plan would also give nothing
    GG_CHECK(!gg::rewrite::headPathPlan(repo.get(), plan).has_value());
}

GG_TEST("rewrite", "head path plan gives nothing when HEAD is on the side branch with a changed C")
{
    HeadPathRepo r = makeHeadPath(s);
    s.git(r.path, {"checkout", "-q", "side"});
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    auto plan = gg::rewrite::replayPlan(repo.get(), {r.a});
    int edited = 0;
    for (auto& step : plan.steps)
        if (step.source == r.c) {
            step.message = "Changed\n";
            ++edited;
        }
    GG_REQUIRE(edited == 1); // the changed C is the reason for "nothing"
    GG_CHECK(!gg::rewrite::headPathPlan(repo.get(), plan).has_value());
}

GG_TEST("rewrite", "head path plan with a detached HEAD matches the branch result")
{
    HeadPathRepo r = makeHeadPath(s);
    s.git(r.path, {"checkout", "-q", "--detach", r.c});
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    const auto cut = gg::rewrite::headPathPlan(repo.get(), gg::rewrite::replayPlan(repo.get(), {r.a}));
    GG_REQUIRE(cut.has_value());
    GG_CHECK_EQ(cut->leftOut, size_t(1));
    GG_CHECK(cut->branches == std::vector<std::string>{"refs/heads/side"});
    GG_CHECK(sources(cut->plan) == (std::vector<std::string>{r.a, r.b, r.c}));
}

GG_TEST("rewrite", "head path plan guard: a non-plain off-path step gives nothing")
{
    HeadPathRepo r = makeHeadPath(s);
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    auto plan = gg::rewrite::replayPlan(repo.get(), {r.a});
    GG_REQUIRE(gg::rewrite::headPathPlan(repo.get(), plan).has_value()); // the plain plan is cut
    int edited = 0;
    for (auto& step : plan.steps)
        if (step.source == r.d) {
            step.message = "Changed\n";
            ++edited;
        }
    GG_REQUIRE(edited == 1);
    GG_CHECK(!gg::rewrite::headPathPlan(repo.get(), plan).has_value());
    plan = gg::rewrite::replayPlan(repo.get(), {r.a});
    plan.keepBranches = true;
    GG_CHECK(!gg::rewrite::headPathPlan(repo.get(), plan).has_value());
}

// HeadPathRepo plus a branch stack on B.
HeadPathRepo makeScopeRepo(Scenario& s)
{
    HeadPathRepo r = makeHeadPath(s);
    s.git(r.path, {"branch", "stack", r.b});
    return r;
}

void rewordFromUi(Scenario& s, const std::string& id, const char* text)
{
    selectCommit(s, id);
    s.setText("//Change information/##message", text);
    s.ctx->ItemClick("//Change information/###save_message");
}

GG_TEST("rewrite", "reword asks the scope: Only main leaves the side branch alone")
{
    HeadPathRepo r = makeScopeRepo(s);
    const std::string stack = s.revParse(r.path, "stack");
    const std::string side = s.revParse(r.path, "side");
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.a, "Reworded A");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only main");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "main~2", "%s") == "Reworded A"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(r.path, "side"), side);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~1"), r.b);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~2"), r.a);
    GG_CHECK(s.revParse(r.path, "main") != r.c);
    GG_CHECK(s.revParse(r.path, "stack") != stack);
    GG_CHECK_STR_EQ(s.revParse(r.path, "stack"), s.revParse(r.path, "main~1"));
    // A is a root: the new history shares no commit with side.
    GG_CHECK(!s.gitMayFail(r.path, {"merge-base", "main", "side"}).ok());
}

GG_TEST("rewrite", "reword asks the scope: Rebase all descendants moves the side branch")
{
    HeadPathRepo r = makeScopeRepo(s);
    const std::string side = s.revParse(r.path, "side");
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.a, "Reworded A");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Rebase all descendants");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "side~2", "%s") == "Reworded A"; }));
    s.settle();
    GG_CHECK(s.revParse(r.path, "side") != side);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~1"), s.revParse(r.path, "main~1"));
}

GG_TEST("rewrite", "reword asks the scope: Cancel changes nothing")
{
    HeadPathRepo r = makeScopeRepo(s);
    const std::string before = everything(s, r.path);
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.a, "Reworded A");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(everything(s, r.path), before);
}

GG_TEST("rewrite", "drop asks the scope: Only main leaves the side branch with the old commit")
{
    HeadPathRepo r = makeScopeRepo(s);
    const std::string side = s.revParse(r.path, "side");
    GG_REQUIRE(s.openRepository(r.path));
    selectCommit(s, r.b);
    ctx->KeyPress(ImGuiKey_D);
    GG_REQUIRE(s.dialogOpen("Discard commit"));
    s.dialogButton("Discard commit", "Discard");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only main");
    GG_CHECK(s.waitUntil([&] { return s.revParse(r.path, "main") != r.c; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(r.path, "side"), side);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side~1"), r.b);
    GG_CHECK(s.gitOut(r.path, {"log", "--format=%s", "main"}) == "C\nA");
}

GG_TEST("rewrite", "reword asks no scope without commits off the HEAD path")
{
    HeadPathRepo r = makeScopeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.c, "Reworded C");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "main", "%s") == "Reworded C"; }));
    GG_CHECK(!s.dialogOpen("Rewrite other branches?", 0.5f));
}

GG_TEST("rewrite", "reword asks no scope in a repository without a side branch")
{
    HeadPathRepo r = makeHeadPath(s);
    s.git(r.path, {"branch", "-q", "-D", "side"});
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.a, "Reworded A");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "main~2", "%s") == "Reworded A"; }));
    GG_CHECK(!s.dialogOpen("Rewrite other branches?", 0.5f));
}

GG_TEST("rewrite", "reword on a detached HEAD: Only current path leaves the side branch alone")
{
    HeadPathRepo r = makeScopeRepo(s);
    s.git(r.path, {"checkout", "-q", "--detach", r.c});
    const std::string side = s.revParse(r.path, "side");
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.a, "Reworded A");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only current path");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "HEAD~2", "%s") == "Reworded A"; }));
    s.settle();
    GG_CHECK(s.head(r.path) != r.c);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side"), side);
}

GG_TEST("rewrite", "the scope dialog comes before the published history dialog")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string published = s.revParse(repo, "origin/main~1");
    s.git(repo, {"checkout", "-q", "-b", "side", published});
    s.commitFile(repo, "side.txt", "s\n", "Side");
    const std::string side = s.head(repo);
    s.git(repo, {"checkout", "-q", "main"});
    GG_REQUIRE(s.openRepository(repo));
    rewordFromUi(s, published, "Rewrite what is on the remote");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only main");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(repo, "side"), side);
}

GG_TEST("rewrite", "edit author asks the scope: Only main leaves the side branch alone")
{
    HeadPathRepo r = makeScopeRepo(s);
    const std::string side = s.revParse(r.path, "side");
    GG_REQUIRE(s.openRepository(r.path));
    selectCommit(s, r.a);
    s.contextMenu("//Change information/**/###author", "Edit author...");
    GG_REQUIRE(s.dialogOpen("Edit author"));
    s.dialogText("Edit author", "name", "Someone Else");
    s.dialogText("Edit author", "email", "someone@example.com");
    s.dialogButton("Edit author", "Save");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only main");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "main~2", "%an") == "Someone Else"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(r.path, "side"), side);
    GG_CHECK_STR_EQ(info(s, r.path, "side~2", "%an"), "Test User");
}

GG_TEST("rewrite", "reword asks the scope: undo after Only main restores every ref")
{
    HeadPathRepo r = makeScopeRepo(s);
    const std::string side = s.revParse(r.path, "side");
    GG_REQUIRE(s.openRepository(r.path));
    const std::string before = everything(s, r.path);
    rewordFromUi(s, r.a, "Reworded A");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only main");
    GG_REQUIRE(s.waitUntil([&] { return info(s, r.path, "main~2", "%s") == "Reworded A"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(r.path, "side"), side);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return everything(s, r.path) == before; }));
    s.settle();
    GG_CHECK_STR_EQ(everything(s, r.path), before);
    GG_CHECK_STR_EQ(s.revParse(r.path, "side"), side);
}

GG_TEST("rewrite", "head path plan keeps a merged branch on the path and counts only off-path steps")
{
    HeadPathRepo r = makeHeadPath(s);
    s.git(r.path, {"checkout", "-q", "-b", "feat", r.b});
    s.commitFile(r.path, "e.txt", "e\n", "E");
    const std::string e = s.head(r.path);
    s.git(r.path, {"checkout", "-q", "main"});
    s.git(r.path, {"merge", "-q", "--no-ff", "-m", "M", "feat"});
    const std::string m = s.head(r.path);
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    const auto plan = gg::rewrite::replayPlan(repo.get(), {r.a});
    const auto cut = gg::rewrite::headPathPlan(repo.get(), plan);
    GG_REQUIRE(cut.has_value());
    GG_CHECK_EQ(cut->leftOut, size_t(1)); // only D of side
    const auto kept = sources(cut->plan);
    GG_CHECK(std::find(kept.begin(), kept.end(), e) != kept.end());
    GG_CHECK(std::find(kept.begin(), kept.end(), m) != kept.end());
    GG_CHECK(std::find(kept.begin(), kept.end(), r.d) == kept.end());
    GG_CHECK(std::find(cut->branches.begin(), cut->branches.end(), "refs/heads/side") != cut->branches.end());
}

GG_TEST("rewrite", "head path plan guard: a kept squash after a removed step gives nothing")
{
    HeadPathRepo r = makeHeadPath(s);
    gg::git2::Repository repo = gg::git2::openRepository(r.path);
    gg::rewrite::Plan plan;
    gg::rewrite::Step off;
    off.source = r.d;
    gg::rewrite::Step kept;
    kept.source = r.c;
    plan.steps = {off, kept};
    GG_CHECK(gg::rewrite::headPathPlan(repo.get(), plan).has_value());
    plan.steps[1].kind = gg::rewrite::Step::Kind::Squash;
    GG_CHECK(!gg::rewrite::headPathPlan(repo.get(), plan).has_value());
}

} // namespace ggtest

namespace ggtest {

GG_TEST("rewrite", "a short commit id throws an error instead of reading an empty optional")
{
    GG_CHECK(!gg::git2::fromHex("abc1234").has_value());
    bool threw = false;
    try {
        gg::git2::fromHexOrThrow("abc1234");
    } catch (const gg::git2::Error&) {
        threw = true;
    }
    GG_CHECK(threw);
}

} // namespace ggtest

namespace ggtest {

GG_TEST("rewrite", "rewrite: a merge where both sides bump the same gitlink and edit other files is clean")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string id1 = "1111111111111111111111111111111111111111";
    const std::string id2 = "2222222222222222222222222222222222222222";
    s.commitFile(repo, "a.txt", "1\n2\n3\n4\n5\n6\n7\n", "A");
    s.git(repo, {"update-index", "--add", "--cacheinfo", "160000," + id1 + ",sub"});
    s.git(repo, {"commit", "-q", "-m", "Add sub"});
    s.git(repo, {"checkout", "-q", "-b", "x", "main"});
    s.git(repo, {"update-index", "--cacheinfo", "160000," + id2 + ",sub"});
    s.git(repo, {"commit", "-q", "-m", "Bump sub in x"});
    s.commitFile(repo, "x.txt", "x\n", "X");
    s.commitFile(repo, "a.txt", "1\n2\n3\n4\n5\n6\nseven\n", "Edit a in x");
    const std::string x = s.head(repo);
    s.git(repo, {"checkout", "-q", "-b", "n", "main"});
    s.git(repo, {"update-index", "--cacheinfo", "160000," + id2 + ",sub"});
    s.git(repo, {"commit", "-q", "-m", "Bump sub in n"});
    s.commitFile(repo, "a.txt", "one\n2\n3\n4\n5\n6\n7\n", "Edit a in n");
    const std::string n = s.head(repo);
    s.git(repo, {"checkout", "-q", "main"});
    gg::rewrite::Plan plan;
    gg::rewrite::Step step;
    step.kind = gg::rewrite::Step::Kind::Merge;
    step.gitMerge = true;
    step.source = x;
    step.sourceParents = false;
    step.parents = {"=" + n, "=" + x};
    plan.steps.push_back(step);
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok && result.unresolved.empty());
}

} // namespace ggtest

namespace ggtest {

namespace {

bool throwsOnPatch(const std::string& patch)
{
    try {
        gg::rewrite::contentPatch(patch, true);
    } catch (const std::runtime_error&) {
        return true;
    }
    return false;
}

} // namespace

GG_TEST("rewrite", "contentPatch throws when the patch has no hunk")
{
    const std::vector<std::pair<const char*, std::string>> cases = {
        {"mode only", "diff --git a/f b/f\nold mode 100644\nnew mode 100755\n"},
        {"binary", "diff --git a/f b/f\nindex 1..2 100644\nBinary files a/f and b/f differ\n"},
        {"empty file", "diff --git a/f b/f\nnew file mode 100644\nindex 0000000..e69de29\n"},
        {"nothing", ""},
    };
    for (const auto& c : cases)
        GG_CHECK_STR_EQ(std::string(c.first) + (throwsOnPatch(c.second) ? " throws" : " returns"), std::string(c.first) + " throws");
}

GG_TEST("rewrite", "contentPatch and reversePatch take the path from the --- and +++ lines")
{
    struct Case {
        const char* name;
        std::string patch;
        bool atOld;
        std::string header;  // contentPatch: the lines before the hunk
        std::string reverse; // reversePatch of that: the lines before the hunk
    };
    const std::string hunk = "@@ -1 +1 @@\n-a\n+b\n";
    const std::string rhunk = "@@ -1 +1 @@\n+a\n-b\n";
    const std::string spaceB = "diff --git a/x b/y.txt b/x b/y.txt\n--- a/x b/y.txt\n+++ b/x b/y.txt\n";
    const std::string oldName = "diff --git a/o.txt b/o.txt\n--- a/o.txt\n+++ b/o.txt\n";
    const std::string newName = "diff --git a/n.txt b/n.txt\n--- a/n.txt\n+++ b/n.txt\n";
    const std::string tab = "diff --git \"a/x\\ty\" \"b/x\\ty\"\n--- \"a/x\\ty\"\n+++ \"b/x\\ty\"\n";
    const std::string accent = "diff --git \"a/\\303\\251\" \"b/\\303\\251\"\n--- \"a/\\303\\251\"\n+++ \"b/\\303\\251\"\n";
    const std::string rename = "rename from o.txt\nrename to n.txt\n--- a/o.txt\n+++ b/n.txt\n";
    const std::vector<Case> cases = {
        {"space b", spaceB + hunk, true, spaceB, spaceB},
        {"rename, old path", "diff --git a/o.txt b/n.txt\n" + rename + hunk, true, oldName, oldName},
        {"rename, new path", "diff --git a/o.txt b/n.txt\n" + rename + hunk, false, newName, newName},
        {"quoted tab", tab + hunk, true, tab, tab},
        {"quoted non-ASCII", accent + hunk, false, accent, accent},
        {"add", "diff --git a/f b/f\nnew file mode 100644\nindex 0..1\n--- /dev/null\n+++ b/f\n" + hunk, false,
            "diff --git a/f b/f\nnew file mode 100644\n--- /dev/null\n+++ b/f\n",
            "diff --git a/f b/f\ndeleted file mode 100644\n--- a/f\n+++ /dev/null\n"},
        {"delete", "diff --git a/f b/f\ndeleted file mode 100644\nindex 1..0\n--- a/f\n+++ /dev/null\n" + hunk, true,
            "diff --git a/f b/f\ndeleted file mode 100644\n--- a/f\n+++ /dev/null\n",
            "diff --git a/f b/f\nnew file mode 100644\n--- /dev/null\n+++ b/f\n"},
    };
    for (const auto& c : cases) {
        const std::string name = std::string(c.name) + "\n";
        const std::string got = gg::rewrite::contentPatch(c.patch, c.atOld);
        GG_CHECK_STR_EQ(name + got, name + c.header + hunk);
        GG_CHECK_STR_EQ(name + gg::rewrite::reversePatch(got), name + c.reverse + rhunk);
    }
}

GG_TEST("rewrite", "reversePatch keeps an empty hunk line and a CRLF line")
{
    const std::string patch = "diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n a\n\n-b\r\n+c\r\n";
    const std::string want = "diff --git a/f b/f\n--- a/f\n+++ b/f\n@@ -1,3 +1,3 @@\n a\n\n+b\r\n-c\r\n";
    GG_CHECK_STR_EQ(gg::rewrite::reversePatch(patch), want);
}

GG_TEST("rewrite", "applyPatchToTree applies patches of odd paths and empty context lines")
{
    const fs::path path = s.fixture(Recipe::Linear);
    s.commitFile(path, "x b/y.txt", "a\n", "space");
#ifndef _WIN32 // Windows file names cannot hold a tab
    s.commitFile(path, "\t.txt", "a\n", "tab");
#endif
    s.commitFile(path, "\xc3\xa9.txt", "a\n", "accent");
    s.commitFile(path, "g.txt", "a\n\nb\n", "gap");
    gg::git2::Repository repo = gg::git2::openRepository(path);
    const std::string tree = gg::trim(s.gitOut(path, {"rev-parse", "HEAD^{tree}"}));
    const std::string hunk = "@@ -1 +1 @@\n-a\n+z\n";
    struct Case {
        const char* name;
        std::string body; // lines after "diff --git"
        std::string file;
    };
    const std::vector<Case> cases = {
        {"space b", "--- a/x b/y.txt\n+++ b/x b/y.txt\n" + hunk, "x b/y.txt"},
#ifndef _WIN32
        {"quoted tab", "--- \"a/\\t.txt\"\n+++ \"b/\\t.txt\"\n" + hunk, "\t.txt"},
#endif
        {"quoted non-ASCII", "--- \"a/\\303\\251.txt\"\n+++ \"b/\\303\\251.txt\"\n" + hunk, "\xc3\xa9.txt"},
        {"empty context line", "--- a/g.txt\n+++ b/g.txt\n@@ -1,3 +1,3 @@\n-a\n+z\n\n b\n", "g.txt"},
    };
    for (const auto& c : cases) {
        const std::string name = std::string(c.name) + "\n";
        const std::string raw = "diff --git a/" + c.file + " b/" + c.file + "\n" + c.body;
        const std::string out = gg::rewrite::applyPatchToTree(repo.get(), tree, gg::rewrite::contentPatch(raw, true));
        GG_CHECK_STR_EQ(name + s.gitOut(path, {"show", out + ":" + c.file}).substr(0, 1), name + "z");
        // The reverse patch takes the change out again.
        const std::string back = gg::rewrite::applyPatchToTree(
            repo.get(), out, gg::rewrite::reversePatch(gg::rewrite::contentPatch(raw, true)));
        GG_CHECK_STR_EQ(name + back, name + tree);
    }
    // Add and delete with /dev/null.
    const std::string add = "diff --git a/n b/n\nnew file mode 100644\nindex 0..1\n--- /dev/null\n+++ b/n\n@@ -0,0 +1 @@\n+q\n";
    const std::string added = gg::rewrite::applyPatchToTree(repo.get(), tree, gg::rewrite::contentPatch(add, false));
    GG_CHECK_STR_EQ(s.gitOut(path, {"show", added + ":n"}), "q");
    const std::string removed = gg::rewrite::applyPatchToTree(
        repo.get(), added, gg::rewrite::reversePatch(gg::rewrite::contentPatch(add, false)));
    GG_CHECK_STR_EQ(removed, tree);
}

GG_TEST("rewrite", "a long run of dropped commits resolves without deep recursion")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::git2::Repository r = gg::git2::openRepository(repo);
    const std::string head = s.head(repo);
    git_oid id;
    GG_REQUIRE(git_oid_fromstr(&id, head.c_str(), GIT_OID_SHA1) == 0);
    git_commit* rawTip = nullptr;
    GG_REQUIRE(git_commit_lookup(&rawTip, r.get(), &id) == 0);
    git_tree* rawTree = nullptr;
    GG_REQUIRE(git_commit_tree(&rawTree, rawTip) == 0);
    git_signature* sig = nullptr;
    GG_REQUIRE(git_signature_new(&sig, "T", "t@example.com", 1700000000, 0) == 0);
    std::vector<std::string> dropped;
    std::string last;
    for (int i = 0; i < 60000; ++i) { // the last one is kept and replayed; the rest are dropped
        git_oid next;
        const git_commit* parents[1] = {rawTip};
        GG_REQUIRE(git_commit_create(&next, r.get(), nullptr, sig, sig, nullptr, "c\n", rawTree, 1, parents) == 0);
        git_commit_free(rawTip);
        rawTip = nullptr;
        GG_REQUIRE(git_commit_lookup(&rawTip, r.get(), &next) == 0);
        last = gg::git2::toHex(next);
        if (i < 59999)
            dropped.push_back(last);
    }
    git_commit_free(rawTip);
    git_tree_free(rawTree);
    git_signature_free(sig);
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {last});
    plan.dropped = dropped;
    gg::rewrite::Rewriter rewriter(repo);
    const gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok);
    // The new commit lives in the rewriter's in-memory store: its parent is the old HEAD, the run is gone.
    git_oid newId;
    GG_REQUIRE(git_oid_fromstr(&newId, result.mapping.at(last).c_str(), GIT_OID_SHA1) == 0);
    git_commit* rawNew = nullptr;
    GG_REQUIRE(git_commit_lookup(&rawNew, rewriter.repository(), &newId) == 0);
    GG_CHECK_STR_EQ(gg::git2::toHex(*git_commit_parent_id(rawNew, 0)), head);
    git_commit_free(rawNew);
}

GG_TEST("rewrite", "reword below a merge: the merge is rewritten with its second parent and tree, all branches move")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string base = s.revParse(repo, "HEAD~3");
    // side comes off an ancestor of the target: the merge holds it as its second parent.
    s.git(repo, {"checkout", "-q", "-b", "side", base});
    s.commitFile(repo, "side.txt", "s\n", "Side");
    const std::string side = s.head(repo);
    s.git(repo, {"checkout", "-q", "main"});
    s.git(repo, {"branch", "mid", "HEAD~1"});
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "Merge side", "side"});
    s.commitFile(repo, "after.txt", "a\n", "After the merge");
    s.git(repo, {"branch", "atMerge", "HEAD~1"});
    const std::string target = s.revParse(repo, "HEAD~4");
    const std::string oldMerge = s.revParse(repo, "atMerge");
    const std::string oldTip = s.head(repo);
    const std::string mergeTree = s.revParse(repo, "atMerge^{tree}");
    const std::string tipTree = s.revParse(repo, "HEAD^{tree}");
    GG_REQUIRE(parentIds(s, repo, "atMerge").size() == 2);
    gg::git2::Repository r = gg::git2::openRepository(repo);
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {target});
    for (auto& step : plan.steps)
        if (step.source == target)
            step.message = "Reworded below the merge\n";
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok && result.changed());
    std::string error;
    GG_REQUIRE(rewriter.apply(plan, result, error, gg::CancelToken()));
    GG_CHECK_STR_EQ(info(s, repo, "HEAD~4", "%s"), "Reworded below the merge");
    // The merge is a new commit with the same second parent and the same tree.
    const auto merge = parentIds(s, repo, "atMerge");
    GG_REQUIRE(merge.size() == 2);
    GG_CHECK(s.revParse(repo, "atMerge") != oldMerge);
    GG_CHECK_STR_EQ(merge[1], side);
    GG_CHECK_STR_EQ(s.revParse(repo, "atMerge^{tree}"), mergeTree);
    GG_CHECK_STR_EQ(s.revParse(repo, "atMerge^1"), s.revParse(repo, "HEAD~2"));
    // Every branch that held an old commit moves with it.
    GG_CHECK(s.head(repo) != oldTip);
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD^{tree}"), tipTree);
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), s.revParse(repo, "atMerge"));
    GG_CHECK_STR_EQ(s.revParse(repo, "side"), side);
    GG_CHECK_STR_EQ(s.revParse(repo, "mid"), s.revParse(repo, "HEAD~3"));
}

// A fixup/squash that adds nothing in Drop mode (git 2.56): history c0, a1 (a=1), h1 (a=2), f0 (a=1).
// f0 was not empty, but a1 already holds its change.
namespace {

struct NoopRepo {
    fs::path path;
    std::string a1, f0, e1x;
};

NoopRepo makeNoop(Scenario& s)
{
    NoopRepo r;
    r.path = s.fixture(Recipe::Empty);
    s.commitFile(r.path, "base.txt", "base\n", "c0 base");
    s.git(r.path, {"switch", "-q", "-c", "side"});
    s.commitFile(r.path, "a.txt", "1\n", "e1x set 1");
    r.e1x = s.head(r.path);
    s.git(r.path, {"switch", "-q", "main"});
    s.commitFile(r.path, "a.txt", "1\n", "a1 set 1");
    r.a1 = s.head(r.path);
    s.commitFile(r.path, "a.txt", "2\n", "h1 set 2");
    s.commitFile(r.path, "a.txt", "1\n", "f0 set 1");
    r.f0 = s.head(r.path);
    return r;
}

gg::rewrite::Step noopStep(const std::string& source, bool amend)
{
    gg::rewrite::Step st;
    st.kind = gg::rewrite::Step::Kind::Squash;
    st.source = source;
    st.amend = amend;
    return st;
}

} // namespace

GG_TEST("rewrite", "Drop: a no-op fixup after exec or after a dropped head keeps the target commit as it is")
{
    const NoopRepo r = makeNoop(s);
    gg::rewrite::Rewriter rewriter(r.path);
    gg::rewrite::Plan plan;
    plan.emptied = gg::rewrite::Emptied::Drop;
    gg::rewrite::Step pick;
    pick.source = r.a1;
    // pick a1; exec true; fixup f0: a1 is fast-forwarded, so the target is a1 itself.
    plan.steps = {pick, noopStep(r.f0, true)};
    gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok);
    GG_CHECK_STR_EQ(result.steps.at(r.f0), r.a1);
    // pick a1; pick e1x (empty there: dropped); fixup f0.
    gg::rewrite::Step head;
    head.source = r.e1x;
    head.sourceParents = false;
    head.parents = {r.a1};
    plan.steps = {pick, head, noopStep(r.f0, false)};
    result = rewriter.compute(plan);
    GG_REQUIRE(result.ok);
    GG_CHECK_STR_EQ(result.steps.at(r.f0), r.a1);
    GG_CHECK_STR_EQ(result.steps.at(r.e1x), r.a1);
}

GG_TEST("rewrite", "Drop: a no-op last squash keeps the group message the step carries")
{
    const fs::path path = s.fixture(Recipe::Empty);
    s.commitFile(path, "base.txt", "base\n", "c0 base");
    s.commitFile(path, "e.txt", "1\n", "e1 set 1");
    const std::string e1 = s.head(path);
    s.commitFile(path, "e.txt", "2\n", "h1 set 2");
    s.commitFile(path, "s.txt", "s\n", "s1 add s");
    const std::string s1 = s.head(path);
    s.commitFile(path, "e.txt", "1\n", "s0 set 1");
    const std::string s0 = s.head(path);
    gg::rewrite::Rewriter rewriter(path);
    gg::rewrite::Plan plan;
    plan.emptied = gg::rewrite::Emptied::Drop;
    gg::rewrite::Step pick;
    pick.source = e1;
    gg::rewrite::Step last = noopStep(s0, false);
    last.message = "edited group message\n";
    plan.steps = {pick, noopStep(s1, false), last};
    const gg::rewrite::Result result = rewriter.compute(plan);
    GG_REQUIRE(result.ok);
    const git_oid id = gg::git2::fromHexOrThrow(result.steps.at(e1));
    git_commit* c = nullptr;
    GG_REQUIRE(git_commit_lookup(&c, rewriter.repository(), &id) == 0);
    GG_CHECK_STR_EQ(git_commit_message(c), "edited group message\n");
    git_commit_free(c);
}

namespace {

// Rewords `commit` (and replays its children) without the UI.
gg::rewrite::Result rewordNow(Scenario& s, const fs::path& repo, const std::string& commit)
{
    const gg::git2::Repository r = gg::git2::openRepository(repo);
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {commit});
    for (auto& step : plan.steps)
        if (step.source == commit)
            step.message = "Reworded\n";
    gg::rewrite::Rewriter rewriter(repo);
    gg::rewrite::Result result = rewriter.compute(plan);
    std::string error;
    const bool applied = result.ok && rewriter.apply(plan, result, error);
    if (!applied)
        s.ctx->LogError("rewrite: %s %s", result.error.c_str(), error.c_str());
    GG_CHECK(applied);
    return result;
}

// Stands in for gpg: it "signs" everything with a fixed text.
void useFakeGpg(Scenario& s, const fs::path& repo)
{
    const fs::path gpg = Scenario::writeTool(s.root(), "fake-gpg",
        "#!/bin/sh\ncat > /dev/null\necho '[GNUPG:] SIG_CREATED ' >&2\n"
        "printf -- '-----BEGIN PGP SIGNATURE-----\\n\\nfake\\n-----END PGP SIGNATURE-----\\n'\n");
    s.git(repo, {"config", "gpg.program", gpg.generic_string()});
}

bool isSigned(Scenario& s, const fs::path& repo, const std::string& rev)
{
    return s.gitOut(repo, {"cat-file", "commit", rev}).find("\ngpgsig ") != std::string::npos;
}

} // namespace

GG_TEST("rewrite", "a commit message that is not UTF-8 does not stop the journal and Undo")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    s.git(repo, {"commit", "-q", "--allow-empty", "-F", "-"}, "caf\xe9 old\n");
    const std::string latin = s.head(repo);
    GG_REQUIRE(s.waitUntil([&] { return s.session()->history().row(ggui::core::Oid::fromHex(latin)) != nullptr; }));
    selectCommit(s, latin);
    s.setText("//Change information/##message", "New text");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.waitUntil([&] { return info(s, repo, "HEAD", "%s") == "New text"; }));
    s.settle();
    GG_CHECK(s.gitgg(repo, {"op", "log"}).ok());
    GG_CHECK(s.gitgg(repo, {"undo"}).ok());
    GG_CHECK_STR_EQ(s.head(repo), latin);
}

GG_TEST("rewrite", "a replayed commit in another encoding keeps its text")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string parent = s.head(repo);
    s.git(repo, {"-c", "i18n.commitEncoding=ISO-8859-1", "commit", "-q", "--allow-empty", "-F", "-"}, "caf\xe9\n");
    GG_CHECK_STR_EQ(info(s, repo, "HEAD", "%s"), "caf\xc3\xa9");
    // A new commit has UTF-8 bytes, so it must not get the header of the configured encoding.
    s.git(repo, {"config", "i18n.commitEncoding", "ISO-8859-1"});
    s.git(repo, {"config", "i18n.logOutputEncoding", "UTF-8"});
    GG_CHECK(s.gitgg(repo, {"new", "-m", "th\xc3\xa9"}).ok());
    GG_CHECK_STR_EQ(info(s, repo, "HEAD", "%s"), "th\xc3\xa9");
    s.git(repo, {"reset", "-q", "--hard", "HEAD~1"});
    rewordNow(s, repo, parent);
    GG_CHECK_STR_EQ(info(s, repo, "HEAD~1", "%s"), "Reworded");
    GG_CHECK_STR_EQ(info(s, repo, "HEAD", "%s"), "caf\xc3\xa9");
}

GG_TEST("rewrite", "the committer comes from an includeIf that only git understands")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(s.root(), "work.inc", "[user]\n\tname = Work Name\n\temail = work@example.com\n");
    s.git(repo, {"remote", "add", "origin", "https://work.example.com/x.git"});
    s.git(repo, {"config", "includeIf.hasconfig:remote.*.url:https://work.example.com/**.path",
                    (s.root() / "work.inc").generic_string()});
    GG_REQUIRE(s.gitOut(repo, {"config", "user.name"}) == "Work Name");
    rewordNow(s, repo, s.head(repo));
    GG_CHECK_STR_EQ(info(s, repo, "HEAD", "%cn <%ce>"), "Work Name <work@example.com>");
}

GG_TEST("rewrite", "commit.gpgSign: rewritten commits are signed again, else the result has a warning")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    useFakeGpg(s, repo);
    s.git(repo, {"config", "commit.gpgSign", "true"});
    s.commitFile(repo, "one.txt", "1\n", "One");
    const std::string one = s.head(repo);
    s.commitFile(repo, "two.txt", "2\n", "Two");
    GG_REQUIRE(isSigned(s, repo, "HEAD") && isSigned(s, repo, "HEAD~1"));
    s.git(repo, {"branch", "stack", one});
    gg::rewrite::Result result = rewordNow(s, repo, one);
    GG_CHECK(isSigned(s, repo, "HEAD") && isSigned(s, repo, "HEAD~1"));
    GG_CHECK(result.signatureWarning().empty());
    // The ids in the result are the ids of the signed commits.
    GG_CHECK_STR_EQ(result.mapping[one], s.revParse(repo, "HEAD~1"));
    GG_CHECK_STR_EQ(result.headAfter, s.head(repo));
    GG_CHECK_STR_EQ(s.revParse(repo, "stack"), s.revParse(repo, "HEAD~1"));
    GG_CHECK_STR_EQ(info(s, repo, "HEAD~1", "%s"), "Reworded");
    // `git gg new` in the middle signs too.
    GG_CHECK(s.gitgg(repo, {"new", "--before", "HEAD~1", "-m", "Inserted"}).ok());
    GG_CHECK(isSigned(s, repo, "HEAD") && isSigned(s, repo, "HEAD~1") && isSigned(s, repo, "HEAD~2"));

    s.git(repo, {"config", "commit.gpgSign", "false"});
    result = rewordNow(s, repo, s.revParse(repo, "HEAD~1"));
    GG_CHECK(!isSigned(s, repo, "HEAD"));
    GG_CHECK_EQ(result.lostSignatures, size_t{2});
    GG_CHECK(!result.signatureWarning().empty());
}

GG_TEST("rewrite", "a resolution file that cannot be read stops the rewrite")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string base = s.head(repo);
    s.commitFile(repo, "b.bin", std::string("a\0b", 3), "bin 1");
    s.commitFile(repo, "b.bin", std::string("a\0c", 3), "bin 2");
    const std::string tip = s.head(repo);
    const gg::git2::Repository r = gg::git2::openRepository(repo);
    gg::rewrite::Plan plan = gg::rewrite::replayPlan(r.get(), {tip});
    GG_REQUIRE(plan.steps.size() == 1);
    plan.steps[0].sourceParents = false;
    plan.steps[0].parents = {"=" + base};
    gg::rewrite::Rewriter probe(repo);
    const gg::rewrite::Result open = probe.compute(plan);
    GG_REQUIRE(open.unresolved.size() == 1);
    gg::rewrite::Resolution missing;
    missing.choice = gg::rewrite::Choice::File;
    missing.file = (s.root() / "gone.bin").string();
    plan.resolutions[gg::rewrite::NonTextConflict::key(open.unresolved[0].step, open.unresolved[0].path)] = missing;
    gg::rewrite::Rewriter rewriter(repo);
    const gg::rewrite::Result result = rewriter.compute(plan);
    GG_CHECK(!result.ok);
    GG_CHECK(result.error.find("gone.bin") != std::string::npos);
    GG_CHECK_STR_EQ(s.head(repo), tip);
}

GG_TEST("rewrite", "a cancelled reword keeps the typed message")
{
    HeadPathRepo r = makeScopeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    rewordFromUi(s, r.a, "Reworded A");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Cancel");
    s.settle();
    selectCommit(s, r.b);
    s.settle();
    selectCommit(s, r.a);
    s.settle();
    // The button is on: the field has the draft, not the message of the commit.
    GG_CHECK(!(ctx->ItemInfo("//Change information/###save_message").ItemFlags & ImGuiItemFlags_Disabled));
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite other branches?"));
    s.dialogButton("Rewrite other branches?", "Only main");
    GG_CHECK(s.waitUntil([&] { return info(s, r.path, "main~2", "%s") == "Reworded A"; }));
    s.settle();
}

} // namespace ggtest
