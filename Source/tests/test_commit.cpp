// Commit, amend, reword HEAD, hooks during commit (§4.3, §4.4, §4.12 A; C1 default).
#include "panels/ChangesPanel.hpp"
#include "panels/InfoPanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"

#include <imgui_internal.h>

namespace ggtest {

namespace {

std::string fileRef(Scenario& s, const char* group, const std::string& path)
{
    return s.child("//Changes", "##files") + "/" + group + "/" + path + "/###file_" + path;
}

std::string headMessage(Scenario& s, const fs::path& repo) { return s.gitOut(repo, {"log", "-1", "--format=%B"}); }

void writeHook(Scenario& s, const fs::path& repo, const std::string& name, const std::string& body)
{
    const fs::path hook = repo / ".git" / "hooks" / name;
    s.write(repo / ".git" / "hooks", name, "#!/bin/sh\n" + body);
    fs::permissions(hook, fs::perms::owner_all);
}

const char* const kSquash = "//###Toolbar/###tb_squash";
const char* const kAmendResolution = "//###Toolbar/Amend resolution##tb_amend_resolution";

bool disabledItem(Scenario& s, const char* ref)
{
    return (s.ctx->ItemInfo(ref).ItemFlags & ImGuiItemFlags_Disabled) != 0;
}

bool statusHas(Scenario& s, size_t staged, size_t unstaged, size_t untracked)
{
    return s.waitUntil([&] {
        const auto st = s.session()->status();
        return st && !st->partial && st->staged.size() == staged && st->unstaged.size() == unstaged
            && st->untracked.size() == untracked;
    });
}

} // namespace

GG_TEST("commit", "commit the index from the toolbar; hooks run natively")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    writeHook(s, repo, "commit-msg", "printf '\\nHook-Trailer: yes\\n' >> \"$1\"\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_CHECK(s.itemText("//###Toolbar/###tb_commit").find("Commit") != std::string::npos);
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Commit staged work");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Commit staged work", 0) == 0; }));
    s.settle();
    GG_CHECK(headMessage(s, repo).find("Hook-Trailer: yes") != std::string::npos);
    // Only the index was committed: b.txt is still unstaged, e.txt (rename) is committed.
    GG_CHECK(s.gitOut(repo, {"diff", "--name-only"}).find("b.txt") != std::string::npos);
    // With HEAD selected the button stays Commit, and the Commit menu has no Amend item.
    ctx->ItemClick(("//History/**/###row_" + s.head(repo)).c_str());
    ctx->Yield(2);
    GG_CHECK(s.itemText("//###Toolbar/###tb_commit").find("Commit") != std::string::npos);
    GG_CHECK(s.itemText("//###Toolbar/###tb_commit").find("Amend") == std::string::npos);
    ctx->MenuClick("//##MainMenuBar/Commit");
    ctx->Yield(2);
    GG_CHECK(!s.itemExists("//$FOCUSED/Amend..."));
    GG_CHECK(s.itemExists("//$FOCUSED/Commit..."));
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->Yield(2);
    // The rename is committed whole: the exact tree change, and d.txt is gone.
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff-tree", "-r", "-M", "--name-status", "--no-commit-id", "HEAD"}),
        "M\ta.txt\nM\tc.txt\nR100\td.txt\te.txt");
    GG_CHECK(s.gitOut(repo, {"ls-tree", "-r", "--name-only", "HEAD"}).find("d.txt") == std::string::npos);
}

GG_TEST("commit", "nothing staged: stage all tracked or the selected files")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f1.txt", "one changed\n");
    s.write(repo, "f2.txt", "two changed\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->changes().rows().size() == 2; }));
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Everything");
    s.comboSelect("//Commit/Nothing is staged##nothing_staged", "Stage all tracked changes and commit (-a)");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Everything", 0) == 0; }));
    s.settle();
    GG_CHECK(s.statusPorcelain(repo).empty());
    // Only the selected file.
    s.write(repo, "f3.txt", "three changed\n");
    s.write(repo, "f4.txt", "four changed\n");
    GG_REQUIRE(s.waitUntil([&] { return s.session()->changes().rows().size() == 2; }));
    ctx->ItemClick(fileRef(s, "Unstaged", "f3.txt").c_str());
    s.contextMenu("//History/**/###row_wt", "Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Only three");
    s.comboSelect("//Commit/Nothing is staged##nothing_staged", "Stage the selected files and commit");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Only three", 0) == 0; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "--name-only", "--format=", "HEAD"}), "f3.txt");
    GG_CHECK(s.gitOut(repo, {"diff", "--name-only"}) == "f4.txt");
}

GG_TEST("commit", "default for nothing staged comes from Settings")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f1.txt", "one changed\n");
    GG_REQUIRE(s.openRepository(repo));
    s.app.openSettings();
    ctx->Yield(2);
    ctx->ItemClick("//Settings/##settings_tabs/Git");
    s.comboSelect("//Settings/##settings_tabs/Git/Commit with nothing staged##nothing_staged", "Stage all tracked changes");
    GG_CHECK(s.app.settings().data().nothingStaged == ggui::NothingStaged::StageAll);
    ctx->WindowClose("//Settings");
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    GG_CHECK(!s.itemExists("//Commit/Nothing is staged##nothing_staged"));
    s.dialogText("Commit", "message", "Default stage all");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return s.statusPorcelain(repo).empty(); }));
    s.settle();
    // "Stage the selected files" as the default: only the file selected in Changes is committed.
    s.app.openSettings();
    ctx->Yield(2);
    ctx->ItemClick("//Settings/##settings_tabs/Git");
    s.comboSelect("//Settings/##settings_tabs/Git/Commit with nothing staged##nothing_staged", "Stage the selected files");
    ctx->WindowClose("//Settings");
    s.write(repo, "f2.txt", "two changed\n");
    s.write(repo, "f3.txt", "three changed\n");
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, "Unstaged", "f3.txt").c_str()); }));
    ctx->ItemClick(fileRef(s, "Unstaged", "f2.txt").c_str());
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Default stage selected");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Default stage selected"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "--name-only", "--format=", "HEAD"}), "f2.txt");
    // Amend with HEAD selected: the message field starts with HEAD's message.
    ctx->ItemClick(("//History/**/###row_" + s.head(repo)).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogCheck("Commit", "amend", "Amend");
    GG_CHECK(s.waitUntil([&] { return s.app.dialogs().current()->text("message") == "Default stage selected\n"; }));
    s.dialogButton("Commit", "Cancel");
}

GG_TEST("commit", "Change information: Commit on the Index commits the staged changes")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f1.txt", "one staged\n");
    s.write(repo, "f2.txt", "two unstaged\n");
    s.git(repo, {"add", "f1.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->staged.size() == 1; }));
    ctx->ItemClick("//History/**/###row_index");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##commit_message"); }));
    GG_CHECK(ctx->ItemInfo("//Change information/###info_commit").ItemFlags & ImGuiItemFlags_Disabled);
    s.setText("//Change information/##commit_message", "From the index");
    ctx->Yield(2);
    ctx->ItemClick("//Change information/###info_commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "From the index"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "--name-only", "--format=", "HEAD"}), "f1.txt");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--name-only"}), "f2.txt");
    GG_CHECK(s.gitOut(repo, {"diff", "--cached", "--name-only"}).empty());
}

GG_TEST("commit", "Change information: Working tree and Index show what the commit would be (author, parent, branch)")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f1.txt", "one staged\n");
    s.write(repo, "f2.txt", "two unstaged\n");
    s.git(repo, {"add", "f1.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->staged.size() == 1; }));
    const std::string name = s.gitOut(repo, {"config", "user.name"});
    const std::string email = s.gitOut(repo, {"config", "user.email"});
    const std::string head = s.head(repo);
    const std::string branch = s.gitOut(repo, {"symbolic-ref", "--short", "HEAD"});
    GG_REQUIRE(!name.empty() && !email.empty());
    for (const char* row : {"###row_wt", "###row_index"}) {
        ctx->ItemClick((std::string("//History/**/") + row).c_str());
        GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/**/###parent_0"); }));
        GG_CHECK(s.waitUntil([&] {
            return s.itemExists("//Change information/**/###author") &&
                   s.itemText("//Change information/**/###author") == name + " <" + email + ">";
        }));
        GG_CHECK(s.itemText("//Change information/**/###parent_0").rfind(head.substr(0, 7), 0) == 0);
        GG_CHECK_STR_EQ(s.itemText("//Change information/**/###branch"), branch);
        GG_CHECK(s.itemExists("//Change information/##commit_message"));
    }
}

GG_TEST("commit", "Change information: Commit on the Working tree leaves staged files staged")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "a.txt", "a\n");
    s.write(repo, "b.txt", "b\n");
    s.git(repo, {"add", "a.txt", "b.txt"});
    s.git(repo, {"commit", "-q", "-m", "add a and b"});
    s.write(repo, "a.txt", "a staged\n");
    s.git(repo, {"add", "a.txt"});
    s.write(repo, "b.txt", "b unstaged\n");
    s.write(repo, "c.txt", "c untracked\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->untracked.size() == 1; }));
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##commit_message"); }));
    s.setText("//Change information/##commit_message", "Worktree only");
    ctx->Yield(2);
    ctx->ItemClick("//Change information/###info_commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Worktree only"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "--name-only", "--format=", "HEAD"}), "b.txt\nc.txt");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--cached", "--name-only"}), "a.txt");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:a.txt"}), "a");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", ":a.txt"}), "a staged");
    GG_CHECK(s.gitOut(repo, {"diff", "--name-only"}).empty());
    GG_CHECK_STR_EQ(s.gitOut(repo, {"status", "--porcelain"}), "M  a.txt");
}

GG_TEST("commit", "Change information: Working tree commit takes only the unstaged hunk of a partly staged file")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string base;
    for (int i = 1; i <= 30; i++)
        base += "line " + std::to_string(i) + "\n";
    s.write(repo, "p.txt", base);
    s.git(repo, {"add", "p.txt"});
    s.git(repo, {"commit", "-q", "-m", "add p"});
    std::string withTop = base;
    withTop.replace(withTop.find("line 2\n"), 7, "line 2 staged\n");
    s.write(repo, "p.txt", withTop);
    s.git(repo, {"add", "p.txt"});
    std::string withBoth = withTop;
    withBoth.replace(withBoth.find("line 28\n"), 8, "line 28 unstaged\n");
    s.write(repo, "p.txt", withBoth);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] {
        return s.session()->status() && s.session()->status()->staged.size() == 1 && s.session()->status()->unstaged.size() == 1;
    }));
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##commit_message"); }));
    s.setText("//Change information/##commit_message", "Bottom hunk");
    ctx->Yield(2);
    ctx->ItemClick("//Change information/###info_commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Bottom hunk"; }));
    s.settle();
    std::string expectHead = base;
    expectHead.replace(expectHead.find("line 28\n"), 8, "line 28 unstaged\n");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:p.txt"}) + "\n", expectHead);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", ":p.txt"}) + "\n", withBoth);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--cached", "--numstat"}), "1\t1\tp.txt");
    GG_CHECK(s.gitOut(repo, {"diff", "--name-only"}).empty());
}

GG_TEST("commit", "failing pre-commit hook goes to the banner; Skip hooks")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    writeHook(s, repo, "pre-commit", "echo 'pre-commit hook says no' >&2\nexit 1\n");
    const std::string before = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Blocked");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return s.app.errorMessage().find("pre-commit hook says no") != std::string::npos; }));
    GG_CHECK(s.dismissError());
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), before);
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Not blocked");
    s.dialogCheck("Commit", "skip_hooks", "Skip hooks (--no-verify)");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Not blocked", 0) == 0; }));
    s.settle();
}

GG_TEST("commit", "failing post-commit hook: the commit exists and no commit failure shows")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    writeHook(s, repo, "post-commit", "echo ran > .git/hook-ran\necho 'post-commit hook says no' >&2\nexit 1\n");
    const std::string before = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogText("Commit", "message", "Post hook fails");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Post hook fails", 0) == 0; }));
    s.settle();
    GG_CHECK(s.head(repo) != before);
    GG_CHECK(fs::exists(repo / ".git" / "hook-ran")); // the hook ran: git ignores the post-commit exit status
    GG_CHECK(s.app.errorMessage().empty());
}

GG_TEST("commit", "amend content and message, message only, Amend from the Working tree menu")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f5.txt", "amended content\n");
    s.git(repo, {"add", "f5.txt"});
    const std::string parent = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.openRepository(repo));
    // Message only: the staged change stays staged.
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogCheck("Commit", "amend", "Amend");
    s.dialogText("Commit", "message", "Reworded only");
    s.dialogCheck("Commit", "message_only", "Change the message only (keep the index out)");
    s.dialogButton("Commit", "Amend");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Reworded only", 0) == 0; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--cached", "--name-only"}), "f5.txt");
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), parent);
    // Amend with the index and a new message.
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogCheck("Commit", "amend", "Amend");
    s.dialogText("Commit", "message", "Amended with content");
    s.dialogButton("Commit", "Amend");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Amended with content", 0) == 0; }));
    s.settle();
    GG_CHECK(s.gitOut(repo, {"diff", "--cached", "--name-only"}).empty());
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:f5.txt"}), "amended content");
    // Amend from the Working tree menu keeps HEAD's message (the field starts with it).
    s.write(repo, "f4.txt", "more\n");
    s.git(repo, {"add", "f4.txt"});
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->staged.size() == 1; }));
    s.contextMenu("//History/**/###row_wt", "Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogCheck("Commit", "amend", "Amend");
    s.dialogButton("Commit", "Amend");
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"show", "HEAD:f4.txt"}) == "more"; }));
    s.settle();
    GG_CHECK(headMessage(s, repo).rfind("Amended with content", 0) == 0);
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), parent);
}

GG_TEST("commit", "Amend checkbox: toggling swaps the commit draft and HEAD's message without losing edits; HEAD need not be selected")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f6.txt", "six\n");
    s.git(repo, {"add", "f6.txt"});
    const std::string headMsg = headMessage(s, repo);
    const std::string older = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.openRepository(repo));
    // Select an older commit: the amend still targets HEAD.
    ctx->ItemClick(("//History/**/###row_" + older).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    auto field = [&] { return s.app.dialogs().current()->text("message"); };
    s.dialogText("Commit", "message", "my draft");
    s.dialogCheck("Commit", "amend", "Amend");
    GG_CHECK(s.waitUntil([&] { return field().rfind(headMsg, 0) == 0; }));
    // HEAD's message is untouched: unticking gives the field back to the commit draft.
    s.dialogCheck("Commit", "amend", "Amend", false);
    GG_CHECK_STR_EQ(field(), "my draft");
    s.dialogCheck("Commit", "amend", "Amend");
    GG_CHECK(field().rfind(headMsg, 0) == 0);
    s.dialogText("Commit", "message", "edited amend text");
    // An edited amend text stays in the field when Amend is unticked.
    s.dialogCheck("Commit", "amend", "Amend", false);
    GG_CHECK_STR_EQ(field(), "edited amend text");
    s.dialogCheck("Commit", "amend", "Amend");
    GG_CHECK_STR_EQ(field(), "edited amend text");
    s.dialogButton("Commit", "Amend");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("edited amend text", 0) == 0; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), older);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:f6.txt"}), "six");
}

GG_TEST("commit", "Amend checkbox: an edited message stays in the field when Amend is unticked")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f7.txt", "seven\n");
    s.git(repo, {"add", "f7.txt"});
    const std::string headMsg = headMessage(s, repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    auto field = [&] { return s.app.dialogs().current()->text("message"); };
    s.dialogText("Commit", "message", "my draft");
    s.dialogCheck("Commit", "amend", "Amend");
    GG_CHECK(s.waitUntil([&] { return field().rfind(headMsg, 0) == 0; }));
    s.dialogText("Commit", "message", "reworded message");
    s.dialogCheck("Commit", "amend", "Amend", false);
    GG_CHECK_STR_EQ(field(), "reworded message");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("reworded message", 0) == 0; }));
    s.settle();
}

GG_TEST("commit", "Amend of a published HEAD asks before rewriting published history; Cancel brings the dialog back")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"reset", "-q", "--hard", "origin/main"}); // HEAD is on the remote now
    const std::string head = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.openRepository(repo));
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.dialogCheck("Commit", "amend", "Amend");
    s.dialogText("Commit", "message", "Reworded published");
    s.dialogCheck("Commit", "message_only", "Change the message only (keep the index out)");
    s.dialogButton("Commit", "Amend");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Cancel");
    // Nothing changed, and the Commit dialog is back as it was.
    GG_REQUIRE(s.dialogOpen("Commit"));
    GG_CHECK(s.app.dialogs().current()->checked("amend"));
    GG_CHECK(s.app.dialogs().current()->checked("message_only"));
    GG_CHECK_STR_EQ(s.app.dialogs().current()->text("message"), "Reworded published");
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD"), head);
    s.dialogButton("Commit", "Amend");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Reworded published", 0) == 0; }));
    s.settle();
    GG_CHECK(s.revParse(repo, "HEAD") != head);
}

GG_TEST("commit", "Amend checkbox is disabled on an unborn HEAD")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    s.write(repo, "a.txt", "a\n");
    s.git(repo, {"add", "a.txt"});
    GG_REQUIRE(s.openRepository(repo));
    ctx->MenuClick("//##MainMenuBar/Commit/Commit...");
    GG_REQUIRE(s.dialogOpen("Commit"));
    ctx->Yield(2);
    GG_CHECK(ctx->ItemInfo("//Commit/Amend##amend").ItemFlags & ImGuiItemFlags_Disabled);
    GG_CHECK(!s.app.dialogs().current()->checked("amend"));
    s.dialogButton("Commit", "Cancel");
}

GG_TEST("commit", "reword HEAD from Change information (amend mode)")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + s.head(repo)).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    s.setText("//Change information/##message", "Better subject\n\nWith a body.");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Better subject\n\nWith a body."; }));
    s.settle();
    // An older commit cannot be reworded here yet (needs history editing): read-only.
    ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD~1")).c_str());
    ctx->Yield(3);
    GG_CHECK(ctx->ItemInfo("//Change information/###save_message").ItemFlags & ImGuiItemFlags_Disabled);
}

GG_TEST("commit", "reword draft survives a selection change")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string head = s.head(repo);
    const std::string older = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.openRepository(repo));
    const std::string msg = "//Change information/##message";
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(msg.c_str()); }));
    s.setText(msg.c_str(), "Unsaved draft");
    ctx->ItemClick(("//History/**/###row_" + older).c_str());
    const char* save = "//Change information/###save_message";
    ctx->Yield(3);
    GG_CHECK(ctx->ItemInfo(save).ItemFlags & ImGuiItemFlags_Disabled); // another commit: no edit
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    ctx->Yield(3);
    // The save button is enabled only while the field differs from the commit message.
    GG_CHECK(s.waitUntil([&] { return !(ctx->ItemInfo(save).ItemFlags & ImGuiItemFlags_Disabled); }));
}

GG_TEST("commit", "Save message button: an unpushed HEAD is saved without a question")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string head = s.head(repo);
    const std::string older = s.revParse(repo, "HEAD~2");
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    GG_CHECK(s.itemLabel("//Change information/###save_message").find("Save message###") == 0);
    s.setText("//Change information/##message", "Amended without asking");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Amended without asking"; }));
    GG_CHECK(s.app.dialogs().current() == nullptr);
    s.settle();
    GG_CHECK(s.head(repo) != head);
    // Not HEAD: the same label, no dialog.
    ctx->ItemClick(("//History/**/###row_" + older).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemLabel("//Change information/###save_message").find("Save message###") == 0; }));
    s.setText("//Change information/##message", "Reworded without asking");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"log", "-1", "--format=%B", "HEAD~2"}) == "Reworded without asking"; }));
    GG_CHECK(s.app.dialogs().current() == nullptr);
}

GG_TEST("commit", "Save message of a pushed HEAD asks before rewriting published history; Cancel changes nothing")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"reset", "-q", "--hard", "origin/main"}); // HEAD is on the remote now
    const std::string head = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    s.setText("//Change information/##message", "Reworded pushed HEAD");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), head);
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Reworded pushed HEAD"; }));
    s.settle();
    GG_CHECK(s.head(repo) != head);
}

GG_TEST("commit", "Save message of a local HEAD above pushed commits is saved without a question")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    GG_REQUIRE(!s.gitOut(repo, {"log", "--format=%H", "origin/main..HEAD"}).empty()); // HEAD is not pushed
    const std::string head = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    s.setText("//Change information/##message", "Reworded local HEAD");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Reworded local HEAD"; }));
    GG_CHECK(s.app.dialogs().current() == nullptr);
}

GG_TEST("commit", "Save message of a pushed commit that is not HEAD asks first; Cancel changes nothing")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string pushed = s.revParse(repo, "origin/main~1");
    const std::string head = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + pushed).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    s.setText("//Change information/##message", "Reworded pushed commit");
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), head);
    GG_CHECK_STR_EQ(s.revParse(repo, "origin/main~1"), pushed);
    GG_CHECK(s.gitOut(repo, {"log", "-1", "--format=%B", pushed}) != "Reworded pushed commit");
}

GG_TEST("commit", "a push while HEAD is shown updates the pushed flag and keeps the edited message")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string head = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->info().details() != nullptr; }));
    GG_CHECK(!s.session()->info().details()->published);
    s.setText("//Change information/##message", "Typed before the push");
    // HEAD becomes pushed from outside the application.
    s.git(repo, {"update-ref", "refs/remotes/origin/main", "HEAD"});
    s.session()->refresh();
    GG_REQUIRE(s.waitUntil([&] { return s.session()->info().details() && s.session()->info().details()->published; }));
    ctx->Yield(3);
    // The field cannot be read from a test: the message that is saved below shows that the typed text stayed.
    ctx->ItemClick("//Change information/###save_message");
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Typed before the push"; }));
}

GG_TEST("commit", "Save message of an unpushed HEAD leaves the staged changes staged")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string head = s.head(repo);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + head).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    s.write(repo, "staged.txt", "staged\n");
    s.git(repo, {"add", "staged.txt"});
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->staged.size() == 1; }));
    s.setText("//Change information/##message", "Amended with a staged file");
    ctx->ItemClick("//Change information/###save_message");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "Amended with a staged file"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--cached", "--name-only"}), "staged.txt");
}

GG_TEST("commit", "commit dialog warns about a staged first-class conflict and still commits")
{
    const fs::path repo = s.fixture(Recipe::Conflicted2);
    // A new staged file that is itself a first-class conflict.
    s.write(repo, "new_conflict.txt", "top\n<<<<<<< side 1\nx=1\n||||||| base\nx=0\n=======\nx=2\n>>>>>>> side 2\nbottom\n");
    s.git(repo, {"add", "new_conflict.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && !s.session()->status()->staged.empty(); }));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    GG_CHECK(s.waitUntil([&] { return !s.session()->commitWarnings().empty(); }));
    ctx->Yield(2);
    GG_CHECK(s.textShown("//Commit", "new_conflict.txt: committing a first-class conflict (2-sided)"));
    // conflict.txt sits unchanged in HEAD: not this commit's doing, not listed.
    GG_CHECK(!s.textShown("//Commit", "conflict.txt: conflict markers"));
    GG_CHECK_EQ(s.session()->commitWarnings().size(), size_t(1));
    s.dialogText("Commit", "message", "Add a conflicted file");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo).rfind("Add a conflicted file", 0) == 0; }));
    s.settle();
    // The next commit touches nothing conflicted: no warning.
    s.write(repo, "unrelated.txt", "hello\n");
    s.git(repo, {"add", "unrelated.txt"});
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->staged.size() == 1; }));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    s.settle();
    ctx->Yield(2);
    GG_CHECK(s.session()->commitWarnings().empty());
    GG_CHECK(!s.textShown("//Commit", "first-class conflict"));
    s.dialogButton("Commit", "Cancel");
}

GG_TEST("commit", "commit dialog warns about broken conflict markers and still commits")
{
    const fs::path repo = s.fixture(Recipe::Conflicted2);
    // Break the region: delete the "=======" separator. HEAD still holds the conflict; the staged
    // edit does not.
    s.write(repo, "conflict.txt", "top\n<<<<<<< side 1\nx=1\n||||||| base\nx=0\nx=2\n>>>>>>> side 2\nbottom\n");
    s.git(repo, {"add", "conflict.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && !s.session()->status()->staged.empty(); }));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    GG_CHECK(s.waitUntil([&] { return !s.session()->commitWarnings().empty(); }));
    ctx->Yield(2);
    GG_CHECK(s.textShown("//Commit", "conflict.txt: conflict markers left at line 2, 7"));
    const std::string before = s.head(repo);
    s.dialogText("Commit", "message", "Break the region");
    s.dialogButton("Commit", "Commit");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != before; }));
    GG_CHECK(headMessage(s, repo).rfind("Break the region", 0) == 0);
}

GG_TEST("commit", "commit dialog warning follows the index while the dialog is open")
{
    const fs::path repo = s.fixture(Recipe::Conflicted2);
    s.write(repo, "new_conflict.txt", "top\n<<<<<<< side 1\nx=1\n||||||| base\nx=0\n=======\nx=2\n>>>>>>> side 2\nbottom\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() != nullptr; }));
    ctx->ItemClick("//###Toolbar/###tb_commit");
    GG_REQUIRE(s.dialogOpen("Commit"));
    ctx->Yield(2);
    GG_CHECK(!s.textShown("//Commit", "first-class conflict"));
    s.git(repo, {"add", "new_conflict.txt"});
    GG_CHECK(s.waitUntil([&] { return !s.session()->commitWarnings().empty(); }));
    ctx->Yield(2);
    GG_CHECK(s.textShown("//Commit", "new_conflict.txt: committing a first-class conflict (2-sided)"));
    s.git(repo, {"reset", "-q", "new_conflict.txt"});
    GG_CHECK(s.waitUntil([&] { return s.session()->commitWarnings().empty(); }));
    ctx->Yield(2);
    GG_CHECK(!s.textShown("//Commit", "first-class conflict"));
    s.dialogButton("Commit", "Cancel");
}

GG_TEST("commit", "Change information: Commit on the Index warns about a staged first-class conflict and still commits")
{
    const fs::path repo = s.fixture(Recipe::Conflicted2);
    s.write(repo, "new_conflict.txt", "top\n<<<<<<< side 1\nx=1\n||||||| base\nx=0\n=======\nx=2\n>>>>>>> side 2\nbottom\n");
    s.git(repo, {"add", "new_conflict.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->staged.size() == 1; }));
    ctx->ItemClick("//History/**/###row_index");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##commit_message"); }));
    GG_CHECK(s.waitUntil([&] { return !s.session()->commitWarnings().empty(); }));
    ctx->Yield(2);
    GG_CHECK(s.textShown("//Change information", "new_conflict.txt: committing a first-class conflict (2-sided)"));
    s.setText("//Change information/##commit_message", "From the index");
    ctx->Yield(2);
    ctx->ItemClick("//Change information/###info_commit");
    GG_CHECK(s.waitUntil([&] { return headMessage(s, repo) == "From the index"; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "--name-only", "--format=", "HEAD"}), "new_conflict.txt");
}

GG_TEST("commit", "Change information: the message field's Word wrap option wraps long lines and persists")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD")).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    const std::string field = "//Change information/##message";
    const std::string longLine(300, 'w'); // no spaces, no newline: wraps by character
    auto lineCount = [&] {
        const ImGuiInputTextState* state = ImGui::GetInputTextState(ctx->ItemInfo(field.c_str()).ID);
        return state ? state->LineCount : 0;
    };
    GG_CHECK(!s.app.settings().data().infoWrapMessage);
    s.setText(field, longLine);
    ctx->Yield(2);
    GG_CHECK_EQ(lineCount(), 1);

    s.contextMenu(field.c_str(), "Word wrap");
    ctx->Yield(2);
    GG_CHECK(s.app.settings().data().infoWrapMessage);
    s.setText(field, longLine);
    ctx->Yield(2);
    GG_CHECK(lineCount() > 1);

    size_t n = 0;
    const char* raw = ImGui::SaveIniSettingsToMemory(&n);
    const std::string ini(raw, n);
    const size_t section = ini.find("[GGUIView][Info]");
    GG_REQUIRE(section != std::string::npos);
    GG_CHECK(ini.find("WrapMessage=1", section) != std::string::npos);
    ImGui::GetIO().WantSaveIniSettings = true;
    ctx->Yield(2);
    GG_REQUIRE(s.waitIdle());
    s.app.resetForTest();
    ctx->Yield(2);
    GG_CHECK(s.app.settings().data().infoWrapMessage);
}

GG_TEST("commit", "Change information: a message field that fits all lines has no scrollbar")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"commit", "--allow-empty", "-q", "-m", "1\n2\n3\n4\n5\n6"}); // git adds a final newline
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD")).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message"); }));
    const std::string field = "//Change information/##message";
    auto child = [&] {
        const ImGuiID id = ctx->GetID(field.c_str());
        for (ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
            if (w->ChildId == id)
                return w;
        return static_cast<ImGuiWindow*>(nullptr);
    };
    for (int lines : {7, 6, 5}) { // only 5 lines are too few for the 6 lines of the message
        s.app.settings().data().infoMessageLines = lines;
        ctx->Yield(3);
        GG_REQUIRE(child() != nullptr);
        GG_CHECK_EQ(child()->ScrollbarY, lines < 6);
        ctx->ItemClick(field.c_str());
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_End);
        ctx->Yield(3);
        GG_CHECK_EQ(child()->ScrollbarY, lines < 6);
        ctx->ItemClick("//History/**/###row_wt");
        ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD")).c_str());
        GG_REQUIRE(s.waitUntil([&] { return s.itemExists(field.c_str()); }));
    }
}

GG_TEST("commit", "Change information: the sizer below the message field resizes it by whole lines and persists")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD")).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##message_sizer"); }));
    const std::string field = "//Change information/##message";
    const std::string sizer = "//Change information/##message_sizer";
    const float lineHeight = ImGui::GetTextLineHeight();
    auto height = [&] { return ctx->ItemInfo(field.c_str()).RectFull.GetHeight(); };
    auto lines = [&] { return s.app.settings().data().infoMessageLines; };
    GG_CHECK_EQ(lines(), 6);
    const float before = height();

    ctx->ItemDragWithDelta(sizer.c_str(), ImVec2(0, 4 * lineHeight));
    ctx->Yield(2);
    GG_CHECK_EQ(lines(), 10);
    GG_CHECK(std::abs(height() - before - 4 * lineHeight) < 1.0f);
    s.screenshot("gg12-info");

    size_t n = 0;
    const char* raw = ImGui::SaveIniSettingsToMemory(&n);
    const std::string ini(raw, n);
    const size_t section = ini.find("[GGUIView][Info]");
    GG_REQUIRE(section != std::string::npos);
    GG_CHECK(ini.find("MessageLines=10", section) != std::string::npos);
    ImGui::GetIO().WantSaveIniSettings = true;
    ctx->Yield(2);
    GG_REQUIRE(s.waitIdle());
    s.app.resetForTest();
    ctx->Yield(2);
    GG_CHECK_EQ(lines(), 10);

    GG_REQUIRE(s.openRepository(repo)); // the reset closed it
    ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD")).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(sizer.c_str()); }));
    GG_CHECK(std::abs(height() - before - 4 * lineHeight) < 1.0f);
    ctx->ItemDragWithDelta(sizer.c_str(), ImVec2(0, -100 * lineHeight));
    ctx->Yield(2);
    GG_CHECK_EQ(lines(), 2);

    ctx->ItemDoubleClick(sizer.c_str());
    ctx->Yield(2);
    GG_CHECK_EQ(lines(), 6);
    GG_CHECK(std::abs(height() - before) < 1.0f);
}

namespace {

// A repo with a staged edit (a.txt) and an unstaged edit (b.txt).
fs::path mixedWorktree(Scenario& s)
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "a.txt", "a\n");
    s.write(repo, "b.txt", "b\n");
    s.git(repo, {"add", "a.txt", "b.txt"});
    s.git(repo, {"commit", "-q", "-m", "add a and b"});
    s.write(repo, "a.txt", "a staged\n");
    s.git(repo, {"add", "a.txt"});
    s.write(repo, "b.txt", "b unstaged\n");
    return repo;
}

void commitFromWorktreeRow(ImGuiTestContext* ctx, Scenario& s, const fs::path& repo, const char* text)
{
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && s.session()->status()->unstaged.size() == 1; }));
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Change information/##commit_message"); }));
    s.setText("//Change information/##commit_message", text);
    ctx->Yield(2);
    ctx->ItemClick("//Change information/###info_commit");
}

} // namespace

GG_TEST("commit", "Working tree commit: a failing pre-commit hook leaves HEAD, index and files as they were")
{
    const fs::path repo = mixedWorktree(s);
    writeHook(s, repo, "pre-commit", "echo 'wt hook says no' >&2\nexit 1\n");
    const std::string before = s.head(repo);
    const std::string status = s.gitOut(repo, {"status", "--porcelain"});
    commitFromWorktreeRow(ctx, s, repo, "Blocked");
    GG_CHECK(s.waitUntil([&] { return s.app.errorMessage().find("wt hook says no") != std::string::npos; }));
    GG_CHECK(s.dismissError());
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), before);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"status", "--porcelain"}), status);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", ":a.txt"}), "a staged");
    GG_CHECK(!fs::exists(repo / ".git" / "gg-commit-index-a"));
    GG_CHECK(!fs::exists(repo / ".git" / "gg-commit-index-b"));
}

GG_TEST("commit", "Working tree commit: an unfinished merge refuses and changes nothing")
{
    const fs::path repo = mixedWorktree(s);
    const std::string before = s.head(repo);
    s.write(repo / ".git", "MERGE_HEAD", before + "\n");
    commitFromWorktreeRow(ctx, s, repo, "Refused");
    GG_CHECK(s.waitUntil([&] { return s.app.errorMessage().find("Finish the merge first") != std::string::npos; }));
    GG_CHECK(s.dismissError());
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), before);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", ":a.txt"}), "a staged");
}

#ifndef _WIN32
// A post-commit hook swaps .git/index for a directory, so the final rename of the new index fails.
// The error must reach the banner, with no crash and no leftover temporary index.
GG_TEST("commit", "Working tree commit: a failing rename of the new index shows an error and keeps the commit")
{
    const fs::path repo = mixedWorktree(s);
    writeHook(s, repo, "post-commit", "echo ran > .git/hook-ran\nmv .git/index .git/index.bak\nmkdir .git/index\n");
    const std::string before = s.head(repo);
    commitFromWorktreeRow(ctx, s, repo, "Rename fails");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != before; }));
    GG_CHECK(s.waitUntil([&] { const ggui::Form* f = s.app.dialogs().current(); return f && f->icon; }));
    const std::string text = s.app.dialogs().current()->message;
    GG_CHECK(text.find("commit " + s.head(repo).substr(0, 7)) != std::string::npos);
    GG_CHECK(text.find("git reset") != std::string::npos);
    GG_CHECK(s.dismissError());
    s.settle();
    GG_CHECK(fs::exists(repo / ".git" / "hook-ran"));
    GG_CHECK(fs::is_directory(repo / ".git" / "index"));
    GG_CHECK_STR_EQ(s.gitOut(repo, {"log", "-1", "--format=%s"}), "Rename fails");
    fs::remove(repo / ".git" / "index"); // put the old index back: the post-test fsck needs a valid repository
    fs::rename(repo / ".git" / "index.bak", repo / ".git" / "index");
    GG_CHECK(!fs::exists(repo / ".git" / "gg-commit-index-a"));
    GG_CHECK(!fs::exists(repo / ".git" / "gg-commit-index-b"));
}
#endif

GG_TEST("commit", "git gg new: an unknown revision fails with exit 128 and moves nothing")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string before = s.head(repo);
    auto r = s.gitgg(repo, {"new", "no-such-rev"});
    GG_CHECK_EQ(r.exitCode, 128);
    GG_CHECK(r.err.find("unknown revision 'no-such-rev'") != std::string::npos);
    GG_CHECK_STR_EQ(s.head(repo), before);
}

GG_TEST("commit", "git gg new: a locked branch ref fails with the git error and keeps HEAD")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string before = s.head(repo);
    const std::string branch = s.gitOut(repo, {"branch", "--show-current"});
    s.write(repo / ".git" / "refs" / "heads", branch + ".lock", "");
    auto r = s.gitgg(repo, {"new", "-m", "Locked"});
    GG_CHECK_EQ(r.exitCode, 128);
    GG_CHECK(r.err.find(".lock") != std::string::npos);
    GG_CHECK_STR_EQ(s.head(repo), before);
    fs::remove(repo / ".git" / "refs" / "heads" / (branch + ".lock"));
    r = s.gitgg(repo, {"new", "-m", "Unlocked"});
    GG_CHECK_EQ(r.exitCode, 0);
}

GG_TEST("commit", "toolbar squash: staged changes, else all modified; Shift adds the untracked files")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string parent = s.revParse(repo, "HEAD~1");
    const std::string message = headMessage(s, repo);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(statusHas(s, 0, 0, 0));
    ctx->Yield(2);
    GG_CHECK(disabledItem(s, kSquash));
    auto squash = [&](bool shift) {
        const std::string head = s.head(repo);
        if (shift)
            ctx->KeyDown(ImGuiMod_Shift);
        ctx->Yield(2);
        ctx->ItemClick(kSquash);
        if (shift)
            ctx->KeyUp(ImGuiMod_Shift);
        GG_CHECK(s.waitUntil([&] { return s.head(repo) != head; }));
        s.settle();
        GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), parent);
        GG_CHECK_STR_EQ(headMessage(s, repo), message);
    };
    auto unstaged = [&] { return s.gitOut(repo, {"diff", "--name-only"}); };
    auto untracked = [&] { return s.gitOut(repo, {"ls-files", "--others", "--exclude-standard"}); };

    // Untracked files only: enabled with Shift only.
    s.write(repo, "new1.txt", "new\n");
    GG_REQUIRE(statusHas(s, 0, 0, 1));
    ctx->Yield(2);
    GG_CHECK(disabledItem(s, kSquash));
    // Nothing staged: all modified files; the untracked file stays.
    s.write(repo, "f1.txt", "row 1\n");
    GG_REQUIRE(statusHas(s, 0, 1, 1));
    squash(false);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:f1.txt"}), "row 1");
    GG_CHECK_STR_EQ(untracked(), "new1.txt");
    // Nothing staged, Shift: the untracked file too.
    s.write(repo, "f1.txt", "row 2\n");
    GG_REQUIRE(statusHas(s, 0, 1, 1));
    squash(true);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:new1.txt"}), "new");
    GG_CHECK(s.statusPorcelain(repo).empty());
    // Some staged: only the staged ones.
    s.write(repo, "f1.txt", "row 3\n");
    s.git(repo, {"add", "f1.txt"});
    s.write(repo, "f2.txt", "row 3\n");
    s.write(repo, "new2.txt", "new\n");
    GG_REQUIRE(statusHas(s, 1, 1, 1));
    squash(false);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:f1.txt"}), "row 3");
    GG_CHECK_STR_EQ(unstaged(), "f2.txt");
    GG_CHECK_STR_EQ(untracked(), "new2.txt");
    // Some staged, Shift: the staged ones and the untracked files.
    s.write(repo, "f1.txt", "row 4\n");
    s.git(repo, {"add", "f1.txt"});
    GG_REQUIRE(statusHas(s, 1, 1, 1));
    squash(true);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:new2.txt"}), "new");
    GG_CHECK_STR_EQ(unstaged(), "f2.txt");
    GG_CHECK(untracked().empty());
}

GG_TEST("commit", "toolbar squash into a published HEAD asks first; Cancel changes nothing")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"reset", "-q", "--hard", "origin/main"}); // HEAD is on the remote now
    const std::string head = s.head(repo);
    const std::string files = s.gitOut(repo, {"ls-files"});
    s.write(repo, files.substr(0, files.find('\n')), "squashed\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(statusHas(s, 0, 1, 0));
    ctx->Yield(2);
    ctx->ItemClick(kSquash);
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Cancel");
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), head);
    GG_CHECK(s.gitOut(repo, {"diff", "--cached", "--name-only"}).empty());
    ctx->ItemClick(kSquash);
    GG_REQUIRE(s.dialogOpen("Rewrite published history?"));
    s.dialogButton("Rewrite published history?", "Rewrite");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != head; }));
    s.settle();
    GG_CHECK(s.statusPorcelain(repo).empty());
}

GG_TEST("commit", "Amend resolution: a resolved conflicted HEAD is confirmed from the toolbar; Undo restores it")
{
    const fs::path repo = s.fixture(Recipe::Conflicted2);
    const std::string head = s.head(repo);
    const std::string parent = s.revParse(repo, "HEAD~1");
    const std::string resolved = "top\nx=3\nbottom\n";
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(kAmendResolution); }));
    GG_CHECK(s.itemExists("//###Toolbar/###tb_head_conflict"));
    GG_CHECK(disabledItem(s, kAmendResolution));
    // One marker left behind: the file is not resolved.
    s.write(repo, "conflict.txt", "top\nx=3\n>>>>>>> side 2\nbottom\n");
    GG_REQUIRE(s.waitUntil([&] {
        const auto st = s.session()->status();
        return st && st->unstaged.size() == 1 && !st->unstaged[0].brokenMarkerLines.empty();
    }));
    ctx->Yield(2);
    GG_CHECK(disabledItem(s, kAmendResolution));
    s.write(repo, "conflict.txt", resolved);
    s.write(repo, "other.txt", "changed\n");
    GG_CHECK(s.waitUntil([&] { return !disabledItem(s, kAmendResolution); }));
    ctx->ItemClick(kAmendResolution);
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != head; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:conflict.txt"}), "top\nx=3\nbottom");
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD~1"), parent);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--name-only"}), "other.txt");
    GG_CHECK(s.waitUntil([&] { return !s.itemExists(kAmendResolution); }));
    ctx->ItemClick("//###Toolbar/###tb_undo");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) == head; }));
    s.settle();
    GG_CHECK_STR_EQ(s.read(repo, "conflict.txt"), resolved);
}

GG_TEST("commit", "toolbar squash: a refusing hook leaves the index as it was")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string head = s.head(repo);
    writeHook(s, repo, "pre-commit", "touch .git/hook-ran\nexit 1\n");
    s.write(repo, "f1.txt", "staged\n");
    s.git(repo, {"add", "f1.txt"});
    s.write(repo, "f2.txt", "unstaged\n");
    s.write(repo, "new.txt", "new\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(statusHas(s, 1, 1, 1));
    ctx->KeyDown(ImGuiMod_Shift); // stages the untracked file before the commit
    ctx->Yield(2);
    ctx->ItemClick(kSquash);
    ctx->KeyUp(ImGuiMod_Shift);
    GG_CHECK(s.waitUntil([&] { return fs::exists(repo / ".git" / "hook-ran"); }));
    s.settle();
    GG_CHECK_STR_EQ(s.head(repo), head);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--cached", "--name-only"}), "f1.txt");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"ls-files", "--others", "--exclude-standard"}), "new.txt");
}

GG_TEST("commit", "toolbar squash reads the index, not the status on screen")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string head = s.head(repo);
    s.write(repo, "f1.txt", "staged\n");
    s.write(repo, "f2.txt", "unstaged\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(statusHas(s, 0, 2, 0));
    s.git(repo, {"add", "f1.txt"});
    s.session()->actions().squashIntoHead(false); // no frame in between: the status is old
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != head; }));
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "HEAD:f1.txt"}), "staged");
    GG_CHECK_STR_EQ(s.gitOut(repo, {"diff", "--name-only"}), "f2.txt");
}

GG_TEST("commit", "toolbar squash into a HEAD with an empty message")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"commit", "-q", "--amend", "--allow-empty-message", "-m", ""});
    const std::string head = s.head(repo);
    s.write(repo, "f1.txt", "squashed\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(statusHas(s, 0, 1, 0));
    ctx->Yield(2);
    ctx->ItemClick(kSquash);
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != head; }));
    s.settle();
    GG_CHECK(headMessage(s, repo).empty());
    GG_CHECK(s.statusPorcelain(repo).empty());
}

} // namespace ggtest
