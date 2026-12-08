// Undo/Redo and the Operations panel (§4.1 Edit, §4.7 Operations, §5 U1).
#include "panels/HistoryPanel.hpp"
#include "shell/App.hpp"
#include "shell/Dialogs.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"

#include "libgg/Journal.hpp"
#include "libgg/Process.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <fstream>
#include <sstream>

namespace ggtest {

namespace {

// Everything Undo restores: refs (with symbolic HEAD), the index and the working tree.
std::string repoState(Scenario& s, const fs::path& repo)
{
    std::string state = s.gitOut(repo, {"for-each-ref", "--format=%(refname) %(objectname)"});
    auto head = s.gitMayFail(repo, {"symbolic-ref", "-q", "HEAD"});
    state += "\nHEAD " + (head.ok() ? gg::trim(head.out) : s.head(repo));
    state += "\n" + s.gitOut(repo, {"ls-files", "-s"});
    state += "\n" + s.gitOut(repo, {"status", "--porcelain=v2", "-uall", "--ignored=no"});
    // Content hash of each modified and untracked file (deleted files show in the status).
    std::string paths;
    std::istringstream list(s.gitOut(repo, {"ls-files", "-m", "-o", "--exclude-standard"}));
    for (std::string line; std::getline(list, line);)
        if (!line.empty() && fs::is_regular_file(repo / line))
            paths += line + "\n";
    state += "\n" + paths + s.git(repo, {"hash-object", "--stdin-paths"}, paths).out;
    return state;
}

size_t opsFrom(Scenario& s, const std::string& src)
{
    size_t n = 0;
    for (const auto& op : s.session()->operations())
        n += op.src == src ? 1 : 0;
    return n;
}

bool undone(Scenario& s, const fs::path& repo, const std::string& expected)
{
    const bool ok = s.waitUntil([&] { return repoState(s, repo) == expected; });
    s.settle();
    return ok;
}

#ifndef _WIN32
// Waits until the newest journal operation is `id` (after a refresh that runs the reconciler).
bool journalHas(Scenario& s, ImGuiTestContext* ctx, const std::string& id)
{
    ctx->KeyPress(ImGuiKey_F5);
    return s.waitUntil([&] {
        const auto& ops = s.session()->operations();
        return !ops.empty() && ops.back().id == id;
    });
}
#endif

} // namespace

namespace {

// A commit on the attached branch made through the app: the toolbar's Commit with one staged file.
void commitOnBranch(ImGuiTestContext* ctx, Scenario& s, const fs::path& repo, const std::string& file)
{
    s.write(repo, file, "x\n");
    s.git(repo, {"add", file});
    s.settle();
    ctx->ItemClick("//###Toolbar/###tb_commit");
    s.dialogOpen("Commit");
    s.dialogText("Commit", "message", "App commit");
    s.dialogButton("Commit", "Commit");
}

} // namespace

GG_TEST("undo", "the repository state compare sees a lost untracked file and changed content")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string clean = repoState(s, repo);
    { std::ofstream(repo / "lost.txt") << "data\n"; }
    const std::string withFile = repoState(s, repo);
    GG_CHECK(withFile != clean);
    { std::ofstream(repo / "lost.txt") << "other\n"; }
    GG_CHECK(repoState(s, repo) != withFile);
    fs::remove(repo / "lost.txt");
    GG_CHECK_STR_EQ(repoState(s, repo), clean);
}

GG_TEST("undo", "the journal says the repository is gone when the git dir is deleted")
{
    // A git dir that does not exist is the same as a deleted one; the harness checks every fixture repo.
    const fs::path gitDir = s.root() / "journal-gone" / ".git";
    gg::journal::Journal journal(gitDir);
    std::error_code ec;
    gg::journal::Operation op;
    op.id = "gone-1";
    std::string error;
    GG_CHECK(!journal.begin(op, &error));
    GG_CHECK(error.find("The repository is gone") != std::string::npos);
    GG_CHECK(error.find("busy") == std::string::npos);
    GG_CHECK(!fs::exists(gitDir, ec));
}

GG_TEST("undo", "undo and redo from the menu, keys and toolbar; Operations lists sources and restores")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    s.showPanel("Operations");
    const std::string before = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return repoState(s, repo) != before; }));
    s.settle();
    const std::string after = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(undone(s, repo, before));
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    GG_CHECK(undone(s, repo, after));
    ctx->MenuClick("//##MainMenuBar/Edit/Undo");
    GG_CHECK(undone(s, repo, before));
    ctx->MenuClick("//##MainMenuBar/Edit/Redo");
    GG_CHECK(undone(s, repo, after));
    // The panel lists ggui's operations (new, undo, redo, ...) and git gg's.
    GG_CHECK(s.waitUntil([&] { return opsFrom(s, "ggui") >= 5; }));
    GG_REQUIRE(s.gitgg(repo, {"new", "-m", "from the command line"}).ok());
    GG_CHECK(s.waitUntil([&] { return opsFrom(s, "git-gg") == 1; }));
    const auto& ops = s.session()->operations();
    const std::string cliOp = ops.back().id;
    s.showPanel("Operations");
    GG_CHECK(s.textShown("//Operations", "git-gg"));
    GG_CHECK(s.textShown("//Operations", "ggui"));
    // Plain git is covered too (the reconciler), so the panel needs no caveat.
    GG_CHECK(!s.textShown("//Operations", "Undo covers ggui and git gg only"));
    // Restore (undo) the command-line operation from its row.
    const std::string row = s.child("//Operations", "##ops_table") + "/**/op_" + cliOp + "/###row";
    GG_REQUIRE(s.itemExists(row.c_str()));
    s.contextMenu(row.c_str(), "Restore (undo this operation)");
    GG_REQUIRE(s.dialogOpen("Restore operation"));
    s.dialogButton("Restore operation", "Restore");
    GG_CHECK(undone(s, repo, after));
}

GG_TEST("undo", "Restore asks first and lists the refs; Cancel moves nothing; Redo reverses a Restore")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    s.showPanel("Operations");
    const std::string start = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return repoState(s, repo) != start; }));
    s.settle();
    const std::string after = repoState(s, repo);
    const auto op = s.session()->operations().back();
    const std::string row = s.child("//Operations", "##ops_table") + "/**/op_" + op.id + "/###row";
    GG_REQUIRE(s.itemExists(row.c_str()));

    // The dialog names each ref with the old and the new short ID, and the working tree.
    s.contextMenu(row.c_str(), "Restore (undo this operation)");
    GG_REQUIRE(s.dialogOpen("Restore operation"));
    const std::string message = s.app.dialogs().current()->message;
    auto shortOf = [](const std::string& v) {
        if (v.rfind("ref:refs/heads/", 0) == 0)
            return v.substr(15);
        return v.find_first_not_of('0') == std::string::npos ? std::string("none") : v.substr(0, 10);
    };
    size_t listed = 0;
    for (const auto& r : op.refs)
        if (r.oldValue != r.newValue && r.ref.rfind("refs/gg/keep/", 0) != 0) {
            GG_CHECK(message.find(r.ref + ": " + shortOf(r.newValue) + " -> " + shortOf(r.oldValue)) != std::string::npos);
            ++listed;
        }
    GG_CHECK(listed > 0);
    GG_CHECK(message.find("ref:refs") == std::string::npos);
    // Cancel changes nothing.
    s.dialogButton("Restore operation", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(repoState(s, repo), after);

    // Confirm moves the refs; Redo gives them back (the libgg journal records the Restore).
    s.contextMenu(row.c_str(), "Restore (undo this operation)");
    GG_REQUIRE(s.dialogOpen("Restore operation"));
    s.dialogButton("Restore operation", "Restore");
    GG_CHECK(undone(s, repo, start));
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    GG_CHECK(undone(s, repo, after));

    // A branch the operation created is listed as going to "none".
    s.git(repo, {"branch", "topic"});
    ctx->KeyPress(ImGuiKey_F5);
    GG_REQUIRE(s.waitUntil([&] {
        const auto& ops = s.session()->operations();
        return !ops.empty() && std::any_of(ops.back().refs.begin(), ops.back().refs.end(),
                                   [](const auto& r) { return r.ref == "refs/heads/topic"; });
    }));
    s.settle(); // the reconcile reload replaces the operations list
    // Copy the id first: s.child runs frames, and a reload frees the string a reference would hold.
    const std::string row2Id = s.session()->operations().back().id;
    const std::string row2 = s.child("//Operations", "##ops_table") + "/**/op_" + row2Id + "/###row";
    s.contextMenu(row2.c_str(), "Restore (undo this operation)");
    GG_REQUIRE(s.dialogOpen("Restore operation"));
    GG_CHECK(s.app.dialogs().current()->message.find("refs/heads/topic: ") != std::string::npos);
    GG_CHECK(s.app.dialogs().current()->message.find(" -> none") != std::string::npos);
    s.dialogButton("Restore operation", "Cancel");
}

GG_TEST("undo", "refusals: nothing to undo, plain git is undone first, local changes in the way")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick("//###Toolbar/###tb_undo");
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("Nothing to undo") != std::string::npos);
    // Nothing to redo: nothing was undone, or something new came after the undo.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("Nothing to redo") != std::string::npos);
    {
        const std::string start = s.head(repo);
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
        GG_REQUIRE(s.waitUntil([&] { return s.head(repo) != start; }));
        s.settle();
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
        GG_REQUIRE(s.waitUntil([&] { return s.head(repo) == start; }));
        s.settle();
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
        GG_REQUIRE(s.waitUntil([&] { return s.head(repo) != start; }));
        s.settle();
        const std::string newer = s.head(repo);
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
        GG_CHECK(s.dismissError());
        GG_CHECK(s.app.errorMessage().find("Nothing to redo") != std::string::npos);
        GG_CHECK_STR_EQ(s.head(repo), newer);
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
        GG_REQUIRE(s.waitUntil([&] { return s.head(repo) == start; }));
        s.settle();
    }

    // A plain git commit (no hooks) after a ggui operation is journaled by the reconciler when Undo
    // runs, so Undo takes it back first (it is the newest operation) instead of refusing.
    const size_t opsBefore = opsFrom(s, "ggui");
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return opsFrom(s, "ggui") == opsBefore + 1; }));
    s.settle();
    const std::string beforePlain = repoState(s, repo);
    s.git(repo, {"commit", "-q", "--allow-empty", "-m", "Plain git"});
    GG_CHECK(repoState(s, repo) != beforePlain);
    ctx->ItemClick("//###Toolbar/###tb_undo");
    GG_CHECK(undone(s, repo, beforePlain));
    GG_CHECK(s.app.dialogs().current() == nullptr);
    GG_CHECK(opsFrom(s, "git") >= 1);

    // Undoing a checkout must rewrite the working tree; a local edit there would be lost, so
    // ggui offers to stash it first.
    s.git(repo, {"switch", "-q", "-c", "other"});
    s.commitFile(repo, "f1.txt", "other content\n", "Other f1");
    s.git(repo, {"switch", "-q", "main"});
    s.showPanel("Branches");
    // A refresh may have seen HEAD on "other" (then "Check out" is disabled): wait for the end state.
    GG_REQUIRE(s.waitUntil([&] {
        return s.itemExists("//Branches/branch_other/###branch_other") && s.session()->snapshot()->headBranch == "main";
    }));
    s.settle();
    s.contextMenu("//Branches/branch_other/###branch_other", "Check out");
    GG_REQUIRE(s.waitUntil([&] { return s.gitOut(repo, {"branch", "--show-current"}) == "other"; }));
    s.settle();
    s.write(repo, "f1.txt", "edited after the checkout\n");
    ctx->ItemClick("//###Toolbar/###tb_undo");
    GG_REQUIRE(s.dialogOpen("Undo would lose changes"));
    s.dialogButton("Undo would lose changes", "Stash and undo");
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"branch", "--show-current"}) == "main"; }));
    s.settle();
    GG_CHECK(s.gitOut(repo, {"stash", "list"}).find("before undo") != std::string::npos);
    GG_CHECK_STR_EQ(s.read(repo, "f1.txt"), "line 1\n");

    // A locked ref: the mutation fails cleanly and leaves nothing half done.
    s.write(repo, "locked.txt", "x\n");
    s.git(repo, {"add", "locked.txt"});
    s.settle();
    const std::string locked = repoState(s, repo);
    const fs::path lock = repo / ".git" / "refs" / "heads" / "main.lock";
    std::ofstream(lock) << "";
    ctx->ItemClick("//###Toolbar/###tb_commit");
    s.dialogOpen("Commit");
    s.dialogText("Commit", "message", "App commit");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("lock") != std::string::npos);
    fs::remove(lock);
    GG_CHECK_STR_EQ(repoState(s, repo), locked);
    s.git(repo, {"rm", "-q", "-f", "--cached", "locked.txt"});
    fs::remove(repo / "locked.txt");
    s.settle();

    // Undo of a checkout while HEAD is locked: the ref update fails and the working tree and
    // index it had already carried back are put back too.
    s.contextMenu("//Branches/branch_other/###branch_other", "Check out");
    GG_REQUIRE(s.waitUntil([&] { return s.gitOut(repo, {"branch", "--show-current"}) == "other"; }));
    s.settle();
    const std::string onOther = repoState(s, repo);
    const fs::path headLock = repo / ".git" / "HEAD.lock";
    std::ofstream(headLock) << "";
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.dismissError());
    fs::remove(headLock);
    GG_CHECK_STR_EQ(repoState(s, repo), onOther);
    GG_CHECK_STR_EQ(s.read(repo, "f1.txt"), "other content\n");
    GG_CHECK(s.statusPorcelain(repo).empty());

    // An operation whose HEAD had no known earlier value (another writer's record): refused.
    s.git(repo, {"switch", "-q", "--detach"});
    s.settle();
    std::ofstream(repo / ".git" / "gg" / "journal", std::ios::app | std::ios::binary)
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"z-1\",\"src\":\"ggui\",\"label\":\"HEAD from nowhere\",\"wt\":\"main\"}\n"
        << "{\"v\":1,\"t\":\"refs\",\"op\":\"z-1\",\"u\":[[\"HEAD\",\"" << std::string(40, '0') << "\",\"" << s.head(repo) << "\"]]}\n"
        << "{\"v\":1,\"t\":\"end\",\"op\":\"z-1\"}\n";
    ctx->KeyPress(ImGuiKey_F5);
    GG_REQUIRE(s.waitUntil([&] {
        const auto& ops = s.session()->operations();
        return !ops.empty() && ops.back().id == "z-1";
    }));
    const std::string detached = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("the previous value of HEAD was not recorded") != std::string::npos);
    GG_CHECK_STR_EQ(repoState(s, repo), detached);
}

GG_TEST("undo", "a corrupt journal line is skipped, not fatal")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string before = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return opsFrom(s, "ggui") == 1; }));
    s.settle();
    std::ofstream(repo / ".git" / "gg" / "journal", std::ios::app) << "{ this is not json\n\x01\x02 garbage\n";
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return opsFrom(s, "ggui") == 2; }));
    s.settle();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    ctx->Yield(2);
    GG_CHECK(s.waitUntil([&] { return opsFrom(s, "ggui") == 3; }));
    s.settle();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(undone(s, repo, before));
    GG_CHECK(s.app.dialogs().current() == nullptr);
}

GG_TEST("undo", "every everyday mutation can be undone")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    GG_REQUIRE(s.openRepository(repo));
    s.showPanel("Branches");
    // Runs `act` (a UI action), waits until the repository changed, then Ctrl+Z must restore it.
    auto check = [&](const char* what, const std::function<void()>& act) {
        s.settle();
        const std::string before = repoState(s, repo);
        act();
        const bool changed = s.waitUntil([&] { return repoState(s, repo) != before; });
        s.settle();
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
        const bool restored = undone(s, repo, before);
        if (!changed || !restored)
            ctx->LogError("undo of '%s': changed=%d restored=%d", what, changed, restored);
        GG_CHECK(changed && restored);
    };
    check("new commit", [&] { ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N); });
    check("create branch", [&] {
        ctx->ItemClick("//Branches/###create_branch");
        s.dialogOpen("Create branch");
        s.dialogText("Create branch", "name", "undo-me");
        s.dialogCheck("Create branch", "checkout", "Check out after creating", false);
        s.dialogButton("Create branch", "Create");
    });
    s.git(repo, {"branch", "victim"});
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Branches/branch_victim/###branch_victim"); }));
    check("rename branch", [&] {
        s.contextMenu("//Branches/branch_victim/###branch_victim", "Rename...");
        s.dialogOpen("Rename branch");
        s.dialogText("Rename branch", "name", "renamed");
        s.dialogButton("Rename branch", "Rename");
    });
    check("delete branch", [&] {
        s.contextMenu("//Branches/branch_victim/###branch_victim", "Forget local");
        s.dialogOpen("Forget local branch");
        s.dialogButton("Forget local branch", "Forget local");
    });
    check("check out", [&] { s.contextMenu("//Branches/branch_victim/###branch_victim", "Check out"); });
    check("tag", [&] {
        s.showPanel("Tags");
        ctx->ItemClick("//Tags/###create_tag");
        s.dialogOpen("Create tag");
        s.dialogText("Create tag", "name", "v-undo");
        s.dialogButton("Create tag", "Create");
    });
    s.write(repo, "f.txt", "staged\n");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((s.child("//Changes", "##files") + "/Untracked/f.txt/###file_f.txt").c_str()); }));
    check("stage", [&] { s.contextMenu((s.child("//Changes", "##files") + "/Untracked/f.txt/###file_f.txt").c_str(), "Stage"); });
    s.git(repo, {"add", "f.txt"});
    check("commit", [&] {
        ctx->ItemClick("//###Toolbar/###tb_commit");
        s.dialogOpen("Commit");
        s.dialogText("Commit", "message", "Undo me");
        s.dialogButton("Commit", "Commit");
    });
    check("amend message", [&] {
        ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
        s.dialogOpen("Commit");
        s.dialogCheck("Commit", "amend", "Amend");
        s.dialogText("Commit", "message", "Amended");
        s.dialogCheck("Commit", "message_only", "Change the message only (keep the index out)");
        s.dialogButton("Commit", "Amend");
    });
    check("stash", [&] {
        ctx->ItemClick("//###Toolbar/###tb_stash");
        s.dialogOpen("Stash changes");
        s.dialogButton("Stash changes", "Stash");
    });
    const fs::path other = s.root() / (repo.filename().string() + "-other");
    s.git(other, {"pull", "-q", "--no-rebase", "origin", "main"});
    s.commitFile(other, "fetched.txt", "x\n", "To fetch");
    s.git(other, {"push", "-q", "origin", "main"});
    check("fetch", [&] { ctx->ItemClick("//###Toolbar/###tb_fetch"); });
    check("edit commit (detaches at the parent)", [&] {
        s.contextMenu(("//History/**/###row_" + s.revParse(repo, "HEAD~1")).c_str(), "Edit commit (checkout detached)");
    });
}

GG_TEST("undo", "journal variants: foreign, torn and future records are skipped; busy and stale locks; a newer format is refused")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string before = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return opsFrom(s, "ggui") == 1; }));
    s.settle();
    const fs::path journal = repo / ".git" / "gg" / "journal";
    const std::string now = std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    // Written by something else: lines that are not records, records with missing or mistyped
    // fields, a newer record version, records whose begin was lost, refs/map payloads of the
    // wrong shape, an unknown record type, operations opened by git processes that are gone
    // (one never closed, one too old), and a torn last line.
    std::ofstream(journal, std::ios::app | std::ios::binary)
        << "\n[1, 2]\n"
        << "{\"op\":\"x\"}\n{\"t\":\"begin\"}\n{\"t\":1,\"op\":\"x\"}\n{\"t\":\"begin\",\"op\":2}\n"
        << "{\"v\":2,\"t\":\"begin\",\"op\":\"from-the-future\"}\n"
        << "{\"v\":1,\"t\":\"end\",\"op\":\"lost\"}\n"
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"t-1\",\"src\":\"git\",\"label\":\"typed by hand\",\"wt\":\"elsewhere\",\"time\":" << now << "}\n"
        << "{\"v\":1,\"t\":\"refs\",\"op\":\"t-1\",\"u\":5}\n"
        << "{\"v\":1,\"t\":\"refs\",\"op\":\"t-1\",\"u\":[7,[\"HEAD\"],[1,\"a\",\"b\"],[\"a\",1,\"b\"],[\"a\",\"b\",1]]}\n"
        << "{\"v\":1,\"t\":\"map\",\"op\":\"t-1\",\"m\":3}\n"
        << "{\"v\":1,\"t\":\"map\",\"op\":\"t-1\",\"m\":[7,[\"a\"],[1,\"b\"],[\"a\",2]]}\n"
        << "{\"v\":1,\"t\":\"index\",\"op\":\"t-1\",\"wt\":\"elsewhere\",\"before\":\"\",\"after\":\"\"}\n"
        << "{\"v\":1,\"t\":\"index\",\"op\":\"t-1\",\"wt\":\"elsewhere\",\"before\":\"\",\"after\":\"\",\"worktree\":true}\n"
        << "{\"v\":1,\"t\":\"future-kind\",\"op\":\"t-1\"}\n"
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"git-999999-1\",\"src\":\"git\",\"label\":\"git gone\",\"time\":" << now << "}\n"
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"git-999998-1\",\"src\":\"git\",\"label\":\"git old\",\"time\":1}\n"
        << "{\"v\":1,\"t\":\"beg";
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return opsFrom(s, "ggui") == 2; }));
    s.settle();
    GG_CHECK(s.waitUntil([&] { return opsFrom(s, "git") == 3; }));
    for (const auto& op : s.session()->operations()) {
        if (op.id == "t-1") {
            GG_CHECK(op.refs.empty());
            GG_CHECK(op.rewrites.empty());
            GG_CHECK(op.index.size() == 1u && op.index[0].worktree);
        }
        if (op.src == "git")
            GG_CHECK(op.ended); // their git processes are gone
    }
    // The torn line stays on its own line: the new record after it is intact.
    GG_CHECK(s.read(repo, ".git/gg/journal").find("{\"v\":1,\"t\":\"beg\n{") != std::string::npos);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return opsFrom(s, "ggui") == 3; }));
    s.settle();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(undone(s, repo, before));
    GG_CHECK(s.app.dialogs().current() == nullptr);

    // Another writer holds the journal lock: the mutation still runs, with a warning that Undo
    // will not know it. A lock left behind long ago is stale and removed.
    const fs::path lock = repo / ".git" / "gg" / "journal.lock";
    std::ofstream(lock) << "";
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_CHECK(s.waitUntil([&] {
        for (const auto& t : s.app.toasts())
            if (t.title == "Undo journal" && t.message.find("journal busy") != std::string::npos)
                return true;
        return false;
    }, 30.0f));
    s.settle();
    fs::last_write_time(lock, fs::file_time_type::clock::now() - std::chrono::hours(1));
    const size_t ggOps = opsFrom(s, "ggui");
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_CHECK(s.waitUntil([&] { return opsFrom(s, "ggui") == ggOps + 1; }));
    s.settle();
    GG_CHECK(!fs::exists(lock));

    // A journal from a newer ggui is not read (nor guessed at): an error, and nothing to undo.
    s.write(repo, ".git/gg/journal", "{\"gg-journal\":99}\n");
    ctx->KeyPress(ImGuiKey_F5);
    GG_CHECK(s.dismissError());
    GG_CHECK(s.app.errorMessage().find("journal written by a newer ggui (format 99)") != std::string::npos);
    // Start a fresh journal with one operation, so the empty list below is a real change.
    // A reload can still read the file: Windows then refuses the delete for a moment.
    GG_REQUIRE(s.waitUntil([&] {
        std::error_code ec;
        fs::remove(repo / ".git" / "gg" / "journal", ec);
        return !ec;
    }));
    ctx->KeyPress(ImGuiKey_F5);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->operations().empty(); }));
    s.settle();
    // A header whose version is not a number counts as the oldest format.
    s.write(repo, ".git/gg/journal", "{\"gg-journal\":\"one\"}\n");
    ctx->KeyPress(ImGuiKey_F5);
    GG_CHECK(s.waitUntil([&] { return s.session()->operations().empty(); }));
    GG_CHECK(s.app.dialogs().current() == nullptr);
}

GG_TEST("undo", "journal: begin records carry the writer's pid and start time")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    gg::journal::Operation op;
    op.id = gg::journal::Journal::newOperationId();
    op.src = "ggui";
    op.label = "pid test";
    op.wt = "main";
    GG_REQUIRE(journal.begin(op));
    GG_REQUIRE(journal.end(op.id, true));
    const gg::ProcessInfo self = gg::selfProcess();
    GG_CHECK(self.pid > 0 && self.start != 0);
    GG_CHECK(gg::processAlive(self.pid, self.start));

    // The raw begin line.
    std::ifstream in(journal.path());
    std::string line;
    nlohmann::json begin;
    while (std::getline(in, line)) {
        const auto j = nlohmann::json::parse(line, nullptr, false);
        if (j.is_object() && j.value("t", std::string()) == "begin")
            begin = j;
    }
    GG_REQUIRE(begin.is_object());
    GG_CHECK(begin.value("pid", static_cast<std::int64_t>(0)) == self.pid);
    GG_CHECK(begin.value("pstart", static_cast<std::uint64_t>(0)) != 0);
    GG_CHECK(begin.value("pstart", static_cast<std::uint64_t>(0)) == self.start);

    // And read() exposes them.
    const auto ops = journal.read();
    GG_REQUIRE(ops.size() == 1u);
    GG_CHECK(ops[0].pid == self.pid);
    GG_CHECK(ops[0].pstart == self.start);
}

GG_TEST("undo", "journal: a stale lock whose mtime changes before the removal is kept")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    const fs::path lock = repo / ".git" / "gg" / "journal.lock";
    fs::create_directories(lock.parent_path());
    std::ofstream(lock) << "";
    fs::last_write_time(lock, fs::file_time_type::clock::now() - std::chrono::hours(1));
    // Another process takes the lock between the stale check and the removal.
    gg::journal::beforeStaleLockRemoveHook = [](const fs::path& p) {
        fs::last_write_time(p, fs::file_time_type::clock::now());
    };
    gg::journal::Operation op;
    op.id = gg::journal::Journal::newOperationId();
    op.src = "ggui";
    op.wt = "main";
    const bool wrote = journal.begin(op);
    gg::journal::beforeStaleLockRemoveHook = nullptr;
    GG_CHECK(!wrote);
    GG_CHECK(fs::exists(lock));
}

GG_TEST("undo", "journal: a transaction appends several records under one lock")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    const fs::path lock = repo / ".git" / "gg" / "journal.lock";
    const std::string id = gg::journal::Journal::newOperationId();
    {
        gg::journal::Journal::Transaction tx(journal);
        GG_REQUIRE(tx.locked());
        GG_CHECK(fs::exists(lock));
        gg::journal::Operation op;
        op.id = id;
        op.src = "ggui";
        op.label = "transaction";
        op.wt = "main";
        GG_CHECK(tx.begin(op));
        GG_CHECK(tx.appendRefs(id, {{"refs/heads/x", std::string(40, '0'), std::string(40, 'a')}}));
        // Reading does not take the lock, so it works while the transaction holds it.
        GG_CHECK(tx.read().size() == 1u);
        GG_CHECK(journal.read().size() == 1u);
        // A plain append from elsewhere finds the journal busy.
        std::string error;
        GG_CHECK(!journal.appendRefs(id, {{"refs/heads/y", std::string(40, '0'), std::string(40, 'b')}}, &error));
        GG_CHECK(error.find("journal busy") != std::string::npos);
        GG_CHECK(tx.end(id, true));
    }
    GG_CHECK(!fs::exists(lock));
    const auto ops = journal.read();
    GG_REQUIRE(ops.size() == 1u);
    GG_CHECK(ops[0].id == id && ops[0].ended && ops[0].ok);
    GG_CHECK(ops[0].refs.size() == 1u && ops[0].refs[0].ref == "refs/heads/x");
    // The lock is free again for plain appends.
    GG_CHECK(journal.appendRefs(id, {{"refs/heads/z", std::string(40, '0'), std::string(40, 'c')}}));
}

GG_TEST("undo", "planUndo refuses when a ref moved outside the journal (the reconciler normally journals such moves first)")
{
    const std::string a(40, 'a'), b(40, 'b'), c(40, 'c');
    gg::journal::Operation op;
    op.id = "p-1";
    op.src = "ggui";
    op.label = "commit";
    op.wt = "main";
    op.ended = true;
    op.refs = {{"refs/heads/main", a, b}};
    const std::vector<gg::journal::Operation> ops{op};
    auto at = [&](const std::string& value) {
        return [value](const std::string&) { return value; };
    };
    const auto ok = gg::journal::planUndo(ops, "main", false, at(b));
    GG_CHECK(ok.ok);
    const auto moved = gg::journal::planUndo(ops, "main", false, at(c));
    GG_CHECK(!moved.ok);
    GG_CHECK(moved.error.find("moved outside the journal") != std::string::npos);
    GG_CHECK(moved.movedRefs == std::vector<std::string>{"refs/heads/main"});
}

GG_TEST("undo", "in a linked worktree: its HEAD and branch are undone; the main worktree's HEAD is left to it")
{
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    const fs::path wt1 = s.root() / (repo.filename().string() + "-wt1");
    const std::string mainBefore = s.revParse(repo, "main");
    const std::string wt1Before = s.revParse(repo, "wt1");
    // (Made before ggui opens the repository: a plain git branch made later would be journaled by
    // the reconciler as the main worktree's newest operation.)
    s.git(repo, {"branch", "side", "main"});
    // A commit in the main worktree, then one in wt1.
    GG_REQUIRE(s.openRepository(repo));
    commitOnBranch(ctx, s, repo, "in-main.txt");
    GG_REQUIRE(s.waitUntil([&] { return s.revParse(repo, "main") != mainBefore; }));
    s.settle();
    GG_REQUIRE(s.openRepository(wt1));
    commitOnBranch(ctx, s, wt1, "in-wt1.txt");
    GG_REQUIRE(s.waitUntil([&] { return s.revParse(repo, "wt1") != wt1Before; }));
    s.settle();
    // Undo in wt1: its own commit first (its HEAD and branch)...
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return s.revParse(repo, "wt1") == wt1Before; }));
    s.settle();
    GG_CHECK_STR_EQ(s.head(wt1), wt1Before);
    // ... then the main worktree's commit: its branch goes back; its HEAD is not wt1's to restore.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return s.revParse(repo, "main") == mainBefore; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"symbolic-ref", "HEAD"}), "refs/heads/main");
    GG_CHECK_STR_EQ(s.gitOut(wt1, {"symbolic-ref", "HEAD"}), "refs/heads/wt1");
    // Redo from wt1 brings the main worktree's commit back.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    GG_CHECK(s.waitUntil([&] { return s.revParse(repo, "main") != mainBefore; }));
    s.settle();
    // A checkout in wt1 moves only wt1's HEAD: undone there; from the main worktree it is not
    // visible (the main worktree's newest own operation is undone instead).
    s.showPanel("Branches");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Branches/branch_side/###branch_side"); }));
    s.contextMenu("//Branches/branch_side/###branch_side", "Check out");
    GG_REQUIRE(s.waitUntil([&] { return s.gitOut(wt1, {"branch", "--show-current"}) == "side"; }));
    s.settle();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return s.gitOut(wt1, {"branch", "--show-current"}) == "wt1"; }));
    s.settle();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    GG_CHECK(s.waitUntil([&] { return s.gitOut(wt1, {"branch", "--show-current"}) == "side"; }));
    s.settle();
    const std::string mainNow = s.revParse(repo, "main");
    GG_REQUIRE(s.openRepository(repo));
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return s.revParse(repo, "main") != mainNow; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(wt1, {"branch", "--show-current"}), "side");
}

GG_TEST("undo", "failed operations are passed over by Undo and Redo")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string start = s.head(repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_N);
    GG_REQUIRE(s.waitUntil([&] { return s.head(repo) != start; }));
    s.settle();
    const std::string made = s.head(repo);
    // A commit its pre-commit hook refuses: a failed operation, the newest in the journal.
    const fs::path hook = repo / ".git" / "hooks" / "pre-commit";
    auto refusedCommit = [&] {
        s.write(repo / ".git" / "hooks", "pre-commit", "#!/bin/sh\nexit 1\n");
        fs::permissions(hook, fs::perms::owner_all);
        s.write(repo, "f1.txt", "staged\n");
        s.git(repo, {"add", "f1.txt"});
        GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && !s.session()->status()->staged.empty(); }));
        ctx->ItemClick("//###Toolbar/###tb_commit");
        GG_REQUIRE(s.dialogOpen("Commit"));
        s.dialogText("Commit", "message", "Refused");
        s.dialogButton("Commit", "Commit");
        GG_CHECK(s.dismissError());
        fs::remove(hook);
        s.git(repo, {"reset", "-q", "--hard"});
        s.settle();
    };
    refusedCommit();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return s.head(repo) == start; }));
    s.settle();
    refusedCommit();
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Y);
    GG_CHECK(s.waitUntil([&] { return s.head(repo) == made; }));
    s.settle();
}

#ifndef _WIN32
GG_TEST("undo", "a worktree step that fails part-way puts the refs, the index and the working tree back (GG-65)")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.head(repo), parent = s.revParse(repo, "HEAD~1");
    const std::string tipTree = s.gitOut(repo, {"rev-parse", "HEAD^{tree}"});
    const std::string parentTree = s.gitOut(repo, {"rev-parse", "HEAD~1^{tree}"});
    const fs::path added = s.root() / (repo.filename().string() + "-gg65");
    s.track(added);
    // One journaled operation that moved a branch, the index with the working tree, and removed a worktree.
    std::ofstream(repo / ".git" / "gg" / "journal", std::ios::app | std::ios::binary)
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"g65-1\",\"src\":\"ggui\",\"label\":\"mixed\",\"wt\":\"main\"}\n"
        << "{\"v\":1,\"t\":\"refs\",\"op\":\"g65-1\",\"u\":[[\"refs/heads/side\",\"" << parent << "\",\"" << tip << "\"]]}\n"
        << "{\"v\":1,\"t\":\"index\",\"op\":\"g65-1\",\"wt\":\"main\",\"before\":\"" << parentTree << "\",\"after\":\"" << tipTree
        << "\",\"worktree\":true}\n"
        << "{\"v\":1,\"t\":\"worktree\",\"op\":\"g65-1\",\"do\":\"remove\",\"path\":" << nlohmann::json(added.string()).dump()
        << ",\"head\":\"" << parent << "\",\"branch\":\"refs/heads/side\"}\n"
        << "{\"v\":1,\"t\":\"end\",\"op\":\"g65-1\"}\n";
    GG_REQUIRE(journalHas(s, ctx, "g65-1"));
    s.settle();
    // The worktree add runs the post-checkout hook, which fails.
    s.write(repo / ".git" / "hooks", "post-checkout", "#!/bin/sh\nexit 1\n");
    fs::permissions(repo / ".git" / "hooks" / "post-checkout", fs::perms::owner_all);
    const std::string state = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.dismissError());
    GG_CHECK_STR_EQ(repoState(s, repo), state);
    GG_CHECK(s.statusPorcelain(repo).empty());
    GG_CHECK_STR_EQ(s.revParse(repo, "side"), tip);
    GG_CHECK(fs::exists(repo / "f5.txt"));
}

GG_TEST("undo", "a failed worktree step puts a re-attached HEAD and its branch back (GG-65)")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side"});
    const std::string tip = s.revParse(repo, "HEAD");
    const std::string parent = s.revParse(repo, "HEAD~1");
    const std::string tipTree = s.gitOut(repo, {"rev-parse", "HEAD^{tree}"});
    const std::string parentTree = s.gitOut(repo, {"rev-parse", "HEAD~1^{tree}"});
    // HEAD is detached at the parent and the branch is there too: the state an operation left.
    s.git(repo, {"switch", "-q", "--detach", "HEAD~1"});
    s.git(repo, {"branch", "-f", "main", parent});
    GG_REQUIRE(s.openRepository(repo));
    const fs::path added = s.root() / (repo.filename().string() + "-gg65b");
    s.track(added);
    std::ofstream(repo / ".git" / "gg" / "journal", std::ios::app | std::ios::binary)
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"g65-2\",\"src\":\"ggui\",\"label\":\"detach\",\"wt\":\"main\"}\n"
        << "{\"v\":1,\"t\":\"refs\",\"op\":\"g65-2\",\"u\":[[\"HEAD\",\"ref:refs/heads/main\",\"" << parent
        << "\"],[\"refs/heads/main\",\"" << tip << "\",\"" << parent << "\"]]}\n"
        << "{\"v\":1,\"t\":\"index\",\"op\":\"g65-2\",\"wt\":\"main\",\"before\":\"" << tipTree << "\",\"after\":\"" << parentTree
        << "\",\"worktree\":true}\n"
        << "{\"v\":1,\"t\":\"worktree\",\"op\":\"g65-2\",\"do\":\"remove\",\"path\":" << nlohmann::json(added.string()).dump()
        << ",\"head\":\"" << parent << "\",\"branch\":\"refs/heads/side\"}\n"
        << "{\"v\":1,\"t\":\"end\",\"op\":\"g65-2\"}\n";
    GG_REQUIRE(journalHas(s, ctx, "g65-2"));
    s.settle();
    s.write(repo / ".git" / "hooks", "post-checkout", "#!/bin/sh\nexit 1\n");
    fs::permissions(repo / ".git" / "hooks" / "post-checkout", fs::perms::owner_all);
    const std::string state = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_REQUIRE(s.waitUntil([&] { return !s.app.errorMessage().empty(); }));
    GG_CHECK(s.app.errorMessage().find("worktrees not restored") == std::string::npos); // (the add itself failed: none was done)
    GG_CHECK(s.dismissError());
    GG_CHECK_STR_EQ(repoState(s, repo), state);
    GG_CHECK(s.gitMayFail(repo, {"symbolic-ref", "-q", "HEAD"}).out.empty()); // still detached
    GG_CHECK_STR_EQ(s.head(repo), parent);
    GG_CHECK_STR_EQ(s.revParse(repo, "main"), parent);
    GG_CHECK(s.statusPorcelain(repo).empty());
    GG_CHECK(!fs::exists(repo / "f5.txt"));
}
#endif

GG_TEST("undo", "undo puts a symbolic HEAD back on its branch (GG-65)")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string before = repoState(s, repo);
    s.git(repo, {"switch", "-q", "--detach", "HEAD~1"});
    GG_REQUIRE(s.waitUntil([&] { return s.gitMayFail(repo, {"symbolic-ref", "-q", "HEAD"}).out.empty(); }));
    s.settle();
    ctx->KeyPress(ImGuiKey_F5);
    GG_REQUIRE(s.waitUntil([&] {
        const auto& ops = s.session()->operations();
        return !ops.empty() && ops.back().src == "git";
    }));
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(undone(s, repo, before));
    GG_CHECK_STR_EQ(s.gitOut(repo, {"symbolic-ref", "HEAD"}), "refs/heads/main");
}

#ifndef _WIN32
GG_TEST("undo", "undo refuses a symbolic ref that was changed meanwhile (GG-65)")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "other"});
    GG_REQUIRE(s.openRepository(repo));
    s.git(repo, {"switch", "-q", "--detach", "HEAD~1"});
    ctx->KeyPress(ImGuiKey_F5);
    GG_REQUIRE(s.waitUntil([&] {
        const auto& ops = s.session()->operations();
        return !ops.empty() && ops.back().src == "git";
    }));
    s.settle();
    // HEAD is pointed at another branch while a fresh ref lock keeps the reconciler from journaling it.
    s.write(repo / ".git" / "refs" / "heads", "zz.lock", "");
    s.git(repo, {"symbolic-ref", "HEAD", "refs/heads/other"});
    const std::string state = repoState(s, repo);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.dismissError());
    fs::remove(repo / ".git" / "refs" / "heads" / "zz.lock");
    GG_CHECK_STR_EQ(repoState(s, repo), state);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"symbolic-ref", "HEAD"}), "refs/heads/other");
}
#endif

namespace {

std::vector<std::string> journalLines(const std::string& text)
{
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line))
        lines.push_back(line);
    return lines;
}

std::string rawRecord(const std::string& type, const std::string& id)
{
    return "{\"v\":1,\"t\":\"" + type + "\",\"op\":\"" + id + "\"}";
}

} // namespace

GG_TEST("undo", "journal: read reports the last line and the byte count of each operation")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    fs::create_directories(journal.dir());
    const std::string header = "{\"gg-journal\":1}", beginA = rawRecord("begin", "a"), beginB = rawRecord("begin", "b");
    const std::string endA = rawRecord("end", "a");
    std::ofstream(journal.path(), std::ios::binary) << header << "\n" << beginA << "\n[1]\n" << beginB << "\n"
        << "{\"v\":2,\"t\":\"end\",\"op\":\"b\"}\n" << endA << "\n" << "{\"v\":1,\"t\":\"beg";
    size_t skipped = 0;
    const auto ops = journal.read(nullptr, &skipped);
    GG_REQUIRE(ops.size() == 2u);
    GG_CHECK(skipped == 3u);
    GG_CHECK(ops[0].id == "a" && ops[0].ended && !ops[1].ended);
    GG_CHECK(ops[0].last == 5u && ops[0].bytes == beginA.size() + endA.size() + 2);
    GG_CHECK(ops[1].last == 3u && ops[1].bytes == beginB.size() + 1);
}

GG_TEST("undo", "journal: retain keeps the header and the records of the later operations in order")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    {
        gg::journal::Journal::Transaction tx(journal);
        GG_REQUIRE(tx.locked());
        for (const char* id : {"o0", "o1", "o2"}) {
            gg::journal::Operation op;
            op.id = id;
            op.src = "ggui";
            op.wt = "main";
            GG_CHECK(tx.begin(op));
        }
        const std::string zero(40, '0');
        GG_CHECK(tx.appendRefs("o2", {{"refs/heads/x", zero, std::string(40, 'a')}}));
        GG_CHECK(tx.end("o0", true));
        for (const char* id : {"o3", "o4"}) {
            gg::journal::Operation op;
            op.id = id;
            op.src = "ggui";
            op.wt = "main";
            GG_CHECK(tx.begin(op));
        }
        GG_CHECK(tx.appendRefs("o3", {{"refs/heads/y", zero, std::string(40, 'b')}}));
        GG_CHECK(tx.end("o2", true));
        GG_CHECK(tx.end("o4", true));
        GG_CHECK(tx.end("o1", true));
        GG_CHECK(tx.end("o3", true));
    }
    const std::string before = s.read(repo, ".git/gg/journal");
    GG_REQUIRE(journal.read().size() == 5u);
    std::vector<std::string> expected;
    for (const auto& line : journalLines(before))
        if (line.find("gg-journal") != std::string::npos
            || (line.find("\"op\":\"o0\"") == std::string::npos && line.find("\"op\":\"o1\"") == std::string::npos))
            expected.push_back(line);
    {
        gg::journal::Journal::Transaction tx(journal);
        std::string error;
        GG_CHECK(tx.retain(0, &error));
        GG_CHECK_STR_EQ(s.read(repo, ".git/gg/journal"), before);
        GG_CHECK(tx.retain(2, &error));
        GG_CHECK(error.empty());
    }
    GG_CHECK(journalLines(s.read(repo, ".git/gg/journal")) == expected);
    const auto ops = journal.read();
    GG_REQUIRE(ops.size() == 3u);
    GG_CHECK(ops[0].id == "o2" && ops[1].id == "o3" && ops[2].id == "o4");
    GG_CHECK(ops[0].refs.size() == 1u && ops[1].refs.size() == 1u);
    GG_CHECK(ops[0].ended && ops[1].ended && ops[2].ended);
}

GG_TEST("undo", "journal: retain changes nothing when a record has a newer version")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    fs::create_directories(journal.dir());
    std::ofstream(journal.path(), std::ios::binary) << "{\"gg-journal\":1}\n" << rawRecord("begin", "a") << "\n"
        << rawRecord("begin", "b") << "\n{\"v\":2,\"t\":\"end\",\"op\":\"b\"}\n";
    const std::string before = s.read(repo, ".git/gg/journal");
    {
        gg::journal::Journal::Transaction tx(journal);
        GG_CHECK(tx.retain(1));
    }
    GG_CHECK_STR_EQ(s.read(repo, ".git/gg/journal"), before);
}

GG_TEST("undo", "journal: retain drops lines with fields of the wrong type and does not throw")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    fs::create_directories(journal.dir());
    std::ofstream(journal.path(), std::ios::binary) << "{\"gg-journal\":1}\n" << rawRecord("begin", "a") << "\n"
        << "{\"op\":5}\n{\"t\":1}\n[1,2]\n{\"t\":\"end\",\"op\":5}\n\n" << rawRecord("begin", "b") << "\n"
        << rawRecord("end", "b") << "\n";
    {
        gg::journal::Journal::Transaction tx(journal);
        std::string error;
        GG_CHECK(tx.retain(1, &error));
    }
    const auto lines = journalLines(s.read(repo, ".git/gg/journal"));
    GG_CHECK(lines == (std::vector<std::string>{"{\"gg-journal\":1}", rawRecord("begin", "b"), rawRecord("end", "b")}));
    size_t skipped = 0;
    GG_CHECK(journal.read(nullptr, &skipped).size() == 1u && skipped == 0u);
}

GG_TEST("undo", "journal: a record with a field of the wrong type is a bad line, not a throw")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    gg::journal::Journal journal(repo / ".git");
    fs::create_directories(journal.dir());
    std::ofstream(journal.path(), std::ios::binary) << "{\"gg-journal\":1}\n" << rawRecord("begin", "a") << "\n"
        << "{\"v\":1,\"t\":\"begin\",\"op\":\"c\",\"src\":5}\n"
        << "{\"v\":1,\"t\":\"end\",\"op\":\"a\",\"ok\":\"no\"}\n";
    size_t skipped = 0;
    std::vector<gg::journal::Operation> ops;
    ops = journal.read(nullptr, &skipped); // a throw fails the test
    GG_CHECK(ops.size() == 1u && skipped == 2u);
    GG_CHECK(ops[0].id == "a" && !ops[0].ended && ops[0].last == 1u);
}

} // namespace ggtest
