// File-level staging and external tools (§4.4).
#include "panels/ChangesPanel.hpp"
#include "shell/App.hpp"
#include "shell/Dialogs.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"
#include "util/Env.hpp"

#include <algorithm>
#include <chrono>

namespace ggtest {

namespace {

using ggui::FileGroup;

std::string fileRef(Scenario& s, const char* group, const std::string& path)
{
    std::string ref = s.child("//Changes", "##files");
    if (group)
        ref += std::string("/") + group;
    return ref + "/" + Scenario::escapeRef(path) + "/###file_" + Scenario::escapeRef(path);
}

std::string groupRef(Scenario& s, const char* group) { return s.child("//Changes", "##files") + "/" + group; }

// Porcelain v2 "XY" code of `path` ("" when clean / unknown; "??" for untracked).
std::string xy(Scenario& s, const fs::path& repo, const std::string& path)
{
    for (const auto& entry : gg::splitNul(s.statusPorcelain(repo))) {
        if (entry.size() > 2 && entry[0] == '?' && entry.substr(2) == path)
            return "??";
        if (entry.size() > 5 && (entry[0] == '1' || entry[0] == '2')) {
            const auto last = entry.rfind(' ');
            if (entry.substr(last + 1) == path)
                return entry.substr(2, 2);
        }
    }
    return "";
}

// The exact `git status --porcelain` lines. gitOut trims a leading blank, so the branch line goes first and is cut.
std::string porcelain(Scenario& s, const fs::path& repo)
{
    const std::string out = s.gitOut(repo, {"status", "--porcelain", "--branch"});
    const size_t eol = out.find('\n');
    return eol == std::string::npos ? "" : out.substr(eol + 1);
}

bool waitXY(Scenario& s, const fs::path& repo, const std::string& path, const std::string& expected)
{
    const bool ok = s.waitUntil([&] { return xy(s, repo, path) == expected; }, 20.0f);
    if (!ok)
        s.ctx->LogError("%s: status '%s', expected '%s'", path.c_str(), xy(s, repo, path).c_str(), expected.c_str());
    s.settle();
    return ok;
}

bool rowsReady(Scenario& s, size_t n)
{
    return s.waitUntil([&] { return s.session()->changes().rows().size() == n; });
}

// Fake diff tool: logs each argument and, per run, one line "L=<left file> R=<right file>" with the contents.
fs::path fakeDiffTool(Scenario& s)
{
    const fs::path log = s.fakeTool("fake-difftool");
    s.fakeTool("fake-difftool", "printf 'L=%s R=%s\\n' \"$(cat \"$1\" 2>/dev/null)\" \"$(cat \"$2\" 2>/dev/null)\" >> '"
        + log.generic_string() + ".content'\n");
    return log;
}

// Waits for the next run of the tool and returns its contents line.
std::string nextDiff(Scenario& s, const fs::path& log, size_t& seen)
{
    const std::string name = log.filename().string() + ".content";
    auto all = [&] { return gg::splitLines(s.read(log.parent_path(), name)); };
    GG_CHECK(s.waitUntil([&] { return all().size() > seen; }));
    const auto l = all();
    if (l.size() <= seen)
        return "<no run>";
    const std::string line = l[seen];
    seen = l.size();
    return line;
}

} // namespace

GG_TEST("staging", "stage, unstage and discard files")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 7));
    // One staging item, picked by the file's state.
    auto shown = [&](const char* label) { return ctx->ItemInfo((std::string("//$FOCUSED/") + label).c_str(), ImGuiTestOpFlags_NoError).ID != 0; };
    ctx->ItemClick(fileRef(s, "Unstaged", "b.txt").c_str(), ImGuiMouseButton_Right);
    GG_CHECK(shown("Stage") && !shown("Unstage"));
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->ItemClick(fileRef(s, "Staged", "a.txt").c_str(), ImGuiMouseButton_Right);
    GG_CHECK(shown("Unstage") && !shown("Stage"));
    ctx->KeyPress(ImGuiKey_Escape);
    s.contextMenu(fileRef(s, "Unstaged", "b.txt").c_str(), "Stage");
    GG_CHECK(waitXY(s, repo, "b.txt", "M."));
    s.contextMenu(fileRef(s, "Staged", "a.txt").c_str(), "Unstage");
    GG_CHECK(waitXY(s, repo, "a.txt", ".M"));
    // Discard the unstaged change of a.txt (unstaged above; not partially staged).
    s.contextMenu(fileRef(s, "Unstaged", "a.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(waitXY(s, repo, "a.txt", ""));
    GG_CHECK_STR_EQ(s.read(repo, "a.txt"), "a\n");
    // Discarding an untracked file deletes it (after confirmation).
    s.contextMenu(fileRef(s, "Untracked", "u.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(s.waitUntil([&] { return !fs::exists(repo / "u.txt"); }));
    s.settle();
}

GG_TEST("staging", "discard fully staged files, not partially staged ones")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 7));
    // Partially staged (c.txt is in both groups): Discard... is disabled on either row.
    for (const char* group : {"Staged", "Unstaged"}) {
        ctx->ItemClick(fileRef(s, group, "c.txt").c_str(), ImGuiMouseButton_Right);
        GG_CHECK(ctx->ItemInfo("//$FOCUSED/Discard...").ItemFlags & ImGuiItemFlags_Disabled);
        ctx->KeyPress(ImGuiKey_Escape);
    }
    // D does nothing on it either.
    ctx->ItemClick(fileRef(s, "Staged", "c.txt").c_str());
    ctx->KeyPress(ImGuiKey_D);
    s.settle();
    GG_CHECK(!s.dialogOpen("Discard changes", 0.5f));
    // A fully staged modified file goes back to HEAD, in the index and the working tree.
    GG_REQUIRE(xy(s, repo, "a.txt") == "M.");
    ctx->ItemClick(fileRef(s, "Staged", "a.txt").c_str(), ImGuiMouseButton_Right);
    GG_CHECK(!(ctx->ItemInfo("//$FOCUSED/Discard...").ItemFlags & ImGuiItemFlags_Disabled));
    ctx->KeyPress(ImGuiKey_Escape);
    s.contextMenu(fileRef(s, "Staged", "a.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(waitXY(s, repo, "a.txt", ""));
    GG_CHECK_STR_EQ(s.read(repo, "a.txt"), "a\n");
}

GG_TEST("staging", "discard a staged new file and a staged rename with the D key")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    s.write(repo, "new.txt", "new\n");
    s.git(repo, {"add", "new.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 8));
    ctx->ItemClick(fileRef(s, "Staged", "new.txt").c_str());
    ctx->KeyPress(ImGuiKey_D);
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(s.waitUntil([&] { return !fs::exists(repo / "new.txt") && xy(s, repo, "new.txt").empty(); }));
    GG_CHECK(s.gitOut(repo, {"ls-files", "new.txt"}).empty());
    s.settle();
    // The renamed file: the new path goes away, the old one comes back.
    ctx->ItemClick(fileRef(s, "Staged", "e.txt").c_str());
    ctx->KeyPress(ImGuiKey_D);
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(s.waitUntil([&] { return fs::exists(repo / "d.txt") && !fs::exists(repo / "e.txt"); }));
    GG_CHECK(waitXY(s, repo, "d.txt", ""));
}

GG_TEST("staging", "Space and Enter toggle staging")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 7));
    ctx->ItemClick(fileRef(s, "Unstaged", "b.txt").c_str());
    ctx->KeyPress(ImGuiKey_Space);
    GG_CHECK(waitXY(s, repo, "b.txt", "M."));
    ctx->ItemClick(fileRef(s, "Staged", "b.txt").c_str());
    ctx->KeyPress(ImGuiKey_Enter);
    GG_CHECK(waitXY(s, repo, "b.txt", ".M"));
}

GG_TEST("staging", "select all and stage all stay fast with many untracked files")
{
    constexpr int kFiles = 5000;
    const fs::path repo = s.fixture(Recipe::Linear);
    for (int i = 0; i < kFiles; ++i)
        s.write(repo, "many/f" + std::to_string(10000 + i) + ".txt", "x\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->changes().rows().size() == kFiles; }, 30.0f));
    ctx->ItemClick(fileRef(s, "Untracked", "many/f10000.txt").c_str());
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_A);
    const auto start = std::chrono::steady_clock::now();
    ctx->ItemClick((groupRef(s, "Untracked") + "/Stage all##stage_all").c_str());
    const auto staged = [&] {
        const auto& rows = s.session()->changes().rows();
        return rows.size() == kFiles && std::all_of(rows.begin(), rows.end(), [](const auto& r) { return r.group == FileGroup::Staged; });
    };
    GG_CHECK(s.waitUntil(staged, 60.0f));
    s.settle();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    ctx->LogInfo("select all + stage all of %d files: %.0f ms", kFiles, ms);
    GG_CHECK(ms < timeBudgetMs(8000));
}

GG_TEST("staging", "stage all, unstage all, stage modified")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 7));
    ctx->ItemClick((groupRef(s, "Staged") + "/Unstage all##unstage_all").c_str());
    GG_CHECK(waitXY(s, repo, "a.txt", ".M"));
    GG_CHECK(s.gitOut(repo, {"diff", "--cached", "--name-only"}).empty());
    ctx->ItemClick((groupRef(s, "Unstaged") + "/Stage modified##stage_modified").c_str());
    GG_CHECK(waitXY(s, repo, "b.txt", "M."));
    GG_CHECK_STR_EQ(xy(s, repo, "u.txt"), "??"); // untracked stays untracked
    // Working tree row menu: Unstage all, Stage all (includes untracked).
    s.contextMenu("//History/**/###row_wt", "Unstage all");
    GG_CHECK(waitXY(s, repo, "b.txt", ".M"));
    s.contextMenu("//History/**/###row_wt", "Stage all");
    GG_CHECK(waitXY(s, repo, "u.txt", "A."));
    s.contextMenu("//History/**/###row_wt", "Unstage all");
    GG_CHECK(waitXY(s, repo, "u.txt", "??"));
    ctx->ItemClick((groupRef(s, "Unstaged") + "/Stage all##stage_all").c_str());
    GG_CHECK(waitXY(s, repo, "u.txt", "A."));
}

GG_TEST("staging", "a deleted file: stage, unstage and discard bring back the exact line and content")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    s.commitFile(repo, "a.txt", "alpha\nsecond line\n", "Add a");
    s.commitFile(repo, "b.txt", "beta\n", "Add b");
    fs::remove(repo / "a.txt");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 1));
    auto status = [&] { return porcelain(s, repo); };
    GG_CHECK_STR_EQ(status(), " D a.txt");
    s.contextMenu(fileRef(s, "Unstaged", "a.txt").c_str(), "Stage");
    GG_CHECK(waitXY(s, repo, "a.txt", "D."));
    GG_CHECK_STR_EQ(status(), "D  a.txt");
    GG_CHECK(!fs::exists(repo / "a.txt"));
    s.contextMenu(fileRef(s, "Staged", "a.txt").c_str(), "Unstage");
    GG_CHECK(waitXY(s, repo, "a.txt", ".D"));
    GG_CHECK_STR_EQ(status(), " D a.txt");
    GG_CHECK(!fs::exists(repo / "a.txt"));
    // Discard of the unstaged deletion restores the file.
    s.contextMenu(fileRef(s, "Unstaged", "a.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(waitXY(s, repo, "a.txt", ""));
    GG_CHECK_STR_EQ(status(), "");
    GG_CHECK_STR_EQ(s.read(repo, "a.txt"), "alpha\nsecond line\n");
    // Discard of the staged deletion restores it too.
    fs::remove(repo / "a.txt");
    s.git(repo, {"add", "a.txt"});
    GG_REQUIRE(waitXY(s, repo, "a.txt", "D."));
    GG_CHECK_STR_EQ(status(), "D  a.txt");
    GG_REQUIRE(s.waitUntil([&] { return ctx->ItemExists(fileRef(s, "Staged", "a.txt").c_str()); }));
    s.contextMenu(fileRef(s, "Staged", "a.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(waitXY(s, repo, "a.txt", ""));
    GG_CHECK_STR_EQ(status(), "");
    GG_CHECK_STR_EQ(s.read(repo, "a.txt"), "alpha\nsecond line\n");
    GG_CHECK_STR_EQ(s.read(repo, "b.txt"), "beta\n");
}

GG_TEST("staging", "an unstaged rename: stage, unstage and discard each half")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    const std::string body = "unique content for rename detection\nsecond line\n";
    s.commitFile(repo, "old.txt", body, "Add old");
    fs::rename(repo / "old.txt", repo / "new.txt");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 2));
    auto status = [&] { return porcelain(s, repo); };
    GG_CHECK_STR_EQ(status(), " D old.txt\n?? new.txt");
    // The new half alone: an added file; the deletion stays unstaged.
    s.contextMenu(fileRef(s, "Untracked", "new.txt").c_str(), "Stage");
    GG_CHECK(waitXY(s, repo, "new.txt", "A."));
    GG_CHECK_STR_EQ(status(), "A  new.txt\n D old.txt");
    s.contextMenu(fileRef(s, "Staged", "new.txt").c_str(), "Unstage");
    GG_CHECK(waitXY(s, repo, "new.txt", "??"));
    GG_CHECK_STR_EQ(status(), " D old.txt\n?? new.txt");
    // The old half alone: a staged deletion.
    s.contextMenu(fileRef(s, "Unstaged", "old.txt").c_str(), "Stage");
    GG_CHECK(waitXY(s, repo, "old.txt", "D."));
    GG_CHECK_STR_EQ(status(), "D  old.txt\n?? new.txt");
    s.contextMenu(fileRef(s, "Staged", "old.txt").c_str(), "Unstage");
    GG_CHECK(waitXY(s, repo, "old.txt", ".D"));
    GG_CHECK_STR_EQ(status(), " D old.txt\n?? new.txt");
    GG_CHECK(!fs::exists(repo / "old.txt"));
    GG_CHECK_STR_EQ(s.read(repo, "new.txt"), body);
    // Discard of the deletion brings the old file back; the new file stays untracked.
    s.contextMenu(fileRef(s, "Unstaged", "old.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(waitXY(s, repo, "old.txt", ""));
    GG_CHECK_STR_EQ(status(), "?? new.txt");
    GG_CHECK_STR_EQ(s.read(repo, "old.txt"), body);
    GG_CHECK_STR_EQ(s.read(repo, "new.txt"), body);
    // Discard of the untracked half removes it: back to the commit.
    s.contextMenu(fileRef(s, "Untracked", "new.txt").c_str(), "Discard...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(s.waitUntil([&] { return !fs::exists(repo / "new.txt"); }));
    s.settle();
    GG_CHECK_STR_EQ(status(), "");
    GG_CHECK_STR_EQ(s.read(repo, "old.txt"), body);
}

GG_TEST("staging", "intent to add, delete; no Track / Untrack")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    s.write(repo, "v.txt", "another untracked\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 8));
    s.contextMenu(fileRef(s, "Untracked", "u.txt").c_str(), "Intent to add");
    GG_CHECK(waitXY(s, repo, "u.txt", ".A"));
    // The menu has no Track / Untrack items (Stage and plain git cover them).
    for (const char* group : {"Untracked", "Unstaged"}) {
        ctx->ItemClick(fileRef(s, group, group == std::string("Untracked") ? "v.txt" : "b.txt").c_str(), ImGuiMouseButton_Right);
        ctx->Yield(2);
        GG_CHECK(ctx->ItemExists("//$FOCUSED/Stage"));
        GG_CHECK(!ctx->ItemExists("//$FOCUSED/Track") && !ctx->ItemExists("//$FOCUSED/Untrack..."));
        ctx->KeyPress(ImGuiKey_Escape);
    }
    // Delete a file from the working tree.
    s.contextMenu(fileRef(s, "Untracked", "v.txt").c_str(), "Delete file...");
    GG_REQUIRE(s.dialogOpen("Delete files"));
    s.dialogButton("Delete files", "Delete");
    GG_CHECK(s.waitUntil([&] { return !fs::exists(repo / "v.txt"); }));
    s.settle();
}

GG_TEST("staging", "drag files between Staged and Unstaged")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 7));
    ctx->ItemDragAndDrop(fileRef(s, "Unstaged", "b.txt").c_str(), (groupRef(s, "Staged") + "/###group").c_str());
    GG_CHECK(waitXY(s, repo, "b.txt", "M."));
    ctx->ItemDragAndDrop(fileRef(s, "Staged", "a.txt").c_str(), (groupRef(s, "Unstaged") + "/###group").c_str());
    GG_CHECK(waitXY(s, repo, "a.txt", ".M"));
}

GG_TEST("staging", "discard all changes from the Working tree menu")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 7));
    s.contextMenu("//History/**/###row_wt", "Discard changes...");
    GG_REQUIRE(s.dialogOpen("Discard changes"));
    ctx->ItemCheck("//Discard changes/Also delete untracked files (1)##untracked");
    s.dialogButton("Discard changes", "Discard");
    GG_CHECK(s.waitUntil([&] { return s.statusPorcelain(repo).empty(); }));
    s.settle();
}

#ifndef _WIN32 // Cancel kills only git on Windows: the sleeping tool stays alive
GG_TEST("staging", "a cancelled merge tool leaves no temporary files in the repository")
{
    const fs::path repo = s.fixture(Recipe::MidMerge);
    s.write(repo, "f.txt.orig", "user file\n");
    const fs::path toolLog = s.fakeTool("merge-tool", "sleep 30\n");
    s.git(repo, {"config", "merge.tool", "testtool"});
    s.git(repo, {"config", "mergetool.testtool.cmd", "merge-tool \"$BASE\" \"$LOCAL\" \"$REMOTE\" \"$MERGED\""});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, "Conflicted", "f.txt").c_str()); }));
    const std::string before = s.statusPorcelain(repo);
    s.contextMenu(fileRef(s, "Conflicted", "f.txt").c_str(), "Resolve with merge tool");
    GG_REQUIRE(s.waitUntil([&] { return !s.read(toolLog.parent_path(), toolLog.filename().string()).empty(); }));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//###Toolbar/Cancel##tb_cancel"); }));
    ctx->ItemClick("//###Toolbar/Cancel##tb_cancel");
    GG_CHECK(s.waitUntil([&] { return s.session()->activities().empty(); }, 5.0f));
    s.settle();
    GG_CHECK_STR_EQ(s.statusPorcelain(repo), before);
    GG_CHECK_STR_EQ(s.read(repo, "f.txt.orig"), "user file\n");
}
#endif

GG_TEST("staging", "external editor, folder and diff tools")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "f1.txt", "edited\n");
    const fs::path editorLog = s.fakeTool("fake-editor");
    const fs::path folderLog = s.fakeTool(kFileManager);
    const fs::path diffLog = fakeDiffTool(s);
    size_t seen = 0;
    ggui::unsetEnv("GIT_EDITOR");
    ggui::unsetEnv("EDITOR");
    s.git(repo, {"config", "core.editor", "fake-editor"});
    s.git(repo, {"config", "diff.tool", "fake"});
    s.git(repo, {"config", "difftool.fake.cmd", "fake-difftool \"$LOCAL\" \"$REMOTE\""});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 1));
    auto logHas = [&](const fs::path& log, const std::string& text) {
        return s.waitUntil([&] { return s.read(log.parent_path(), log.filename().string()).find(text) != std::string::npos; });
    };
    s.contextMenu(fileRef(s, "Unstaged", "f1.txt").c_str(), "Open working-copy file");
    GG_CHECK(logHas(editorLog, "f1.txt"));
    s.contextMenu(fileRef(s, "Unstaged", "f1.txt").c_str(), "Open containing folder");
    GG_CHECK(logHas(folderLog, repo.string()));
    // Unstaged: "Before" (the index) against the working tree.
    s.contextMenu(fileRef(s, "Unstaged", "f1.txt").c_str(), "Compare/\"Before\" vs Working tree");
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L=line 1 R=edited");
    s.settle();
    // A commit's file: its diff against the parent.
    ctx->ItemClick(("//History/**/###row_" + s.head(repo)).c_str());
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->changes().rows().empty(); }));
    s.contextMenu(fileRef(s, nullptr, "f5.txt").c_str(), "Compare/Show diff");
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L= R=line 5");
    s.settle();
    // "Before" against the working tree (f5.txt is new in this commit: it differs).
    s.contextMenu(fileRef(s, nullptr, "f5.txt").c_str(), "Compare/\"Before\" vs Working tree");
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L= R=line 5");
    s.settle();
    // With "Compare with" set, Compare is one item: "Before" against the target.
    ctx->ItemClick(("//History/**/###row_" + s.revParse(repo, "HEAD~3")).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, nullptr, "f5.txt").c_str()) || !s.session()->changes().rows().empty(); }));
    ctx->ItemInputValue("//Changes/##compare_with", "HEAD");
    GG_REQUIRE(s.waitUntil([&] { return s.session()->changes().compareTarget().kind == ggui::CompareTarget::Rev; }));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, nullptr, "f5.txt").c_str()); }));
    s.contextMenu(fileRef(s, nullptr, "f5.txt").c_str(), "Compare");
    // The old side is the compare target (HEAD, has f5), the new side is the selected commit (no f5).
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L=line 5 R=");
    s.settle();
    ctx->ItemInputValue("//Changes/##compare_with", "");
    // A staged file: the index against HEAD.
    s.git(repo, {"add", "f1.txt"});
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, "Staged", "f1.txt").c_str()); }));
    s.contextMenu(fileRef(s, "Staged", "f1.txt").c_str(), "Compare/Show diff");
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L=line 1 R=edited");
    s.settle();
}

GG_TEST("staging", "double-click opens new files in the editor, others in the diff tool")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.commitFile(repo, "f2.txt", "changed\n", "Change f2");
    s.write(repo, "f1.txt", "edited\n");
    s.write(repo, "new.txt", "new\n");
    const fs::path editorLog = s.fakeTool("fake-editor");
    const fs::path diffLog = fakeDiffTool(s);
    size_t seen = 0;
    ggui::unsetEnv("GIT_EDITOR");
    ggui::unsetEnv("EDITOR");
    s.git(repo, {"config", "core.editor", "fake-editor"});
    s.git(repo, {"config", "diff.tool", "fake"});
    s.git(repo, {"config", "difftool.fake.cmd", "fake-difftool \"$LOCAL\" \"$REMOTE\""});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(rowsReady(s, 2));
    auto lines = [&](const fs::path& log) { return gg::splitLines(s.read(log.parent_path(), log.filename().string())); };
    auto logHas = [&](const fs::path& log, const std::string& text) {
        return s.waitUntil([&] { return s.read(log.parent_path(), log.filename().string()).find(text) != std::string::npos; });
    };
    // A new file opens in the editor; staging does not change.
    ctx->ItemDoubleClick(fileRef(s, "Untracked", "new.txt").c_str());
    GG_CHECK(logHas(editorLog, "new.txt"));
    s.settle();
    GG_CHECK_STR_EQ(xy(s, repo, "new.txt"), "??");
    GG_CHECK(lines(diffLog).empty());
    // A modified file opens in the diff tool: the index against the working tree.
    ctx->ItemDoubleClick(fileRef(s, "Unstaged", "f1.txt").c_str());
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L=line 1 R=edited");
    s.settle();
    GG_CHECK_STR_EQ(xy(s, repo, "f1.txt"), ".M");
    // In a commit: the parent's version against the commit's.
    ctx->ItemClick(("//History/**/###row_" + s.head(repo)).c_str());
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->changes().rows().empty(); }));
    ctx->ItemDoubleClick(fileRef(s, nullptr, "f2.txt").c_str());
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L=line 2 R=changed");
    s.settle();
    // A staged file, and a stash's working tree and index parts.
    s.write(repo, "f4.txt", "in the index\n");
    s.git(repo, {"add", "f4.txt"});
    s.write(repo, "f4.txt", "and in the working tree\n");
    s.git(repo, {"stash", "push", "-q"});
    s.write(repo, "f3.txt", "staged\n");
    s.git(repo, {"add", "f3.txt"});
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, "Staged", "f3.txt").c_str()); }));
    ctx->ItemDoubleClick(fileRef(s, "Staged", "f3.txt").c_str());
    GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), "L=line 3 R=staged");
    s.settle();
    s.showPanel("Stashes");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Stashes/stash_0/###row"); }));
    ctx->ItemClick("//Stashes/stash_0/###row");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef(s, "Index", "f4.txt").c_str()); }));
    const std::pair<const char*, const char*> parts[] = {
        {"Working tree", "L=line 4 R=and in the working tree"}, {"Index", "L=line 4 R=in the index"}};
    for (const auto& [part, want] : parts) {
        ctx->ItemDoubleClick(fileRef(s, part, "f4.txt").c_str());
        GG_CHECK_STR_EQ(nextDiff(s, diffLog, seen), want);
        s.settle();
    }
}

GG_TEST("staging", "a file name with pattern characters means only that file")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    s.commitFile(repo, "a[1].txt", "old\n", "One");
    s.commitFile(repo, "a1.txt", "old\n", "Two");
    s.write(repo, "a[1].txt", "new\n");
    s.write(repo, "a1.txt", "new\n");
    s.write(repo, "u[1].txt", "new\n");
    s.write(repo, "u1.txt", "new\n");
    GG_REQUIRE(s.openRepository(repo));
    auto& actions = s.session()->actions();
    actions.stage({"a[1].txt"});
    s.settle();
    GG_CHECK_STR_EQ(xy(s, repo, "a[1].txt"), "M.");
    GG_CHECK_STR_EQ(xy(s, repo, "a1.txt"), ".M");
    actions.unstage({"a[1].txt"});
    s.settle();
    GG_CHECK_STR_EQ(xy(s, repo, "a[1].txt"), ".M");
    actions.discard({"a[1].txt"}, {"u[1].txt"});
    s.settle();
    GG_CHECK_STR_EQ(s.read(repo, "a[1].txt"), "old\n");
    GG_CHECK_STR_EQ(s.read(repo, "a1.txt"), "new\n");
    GG_CHECK(!fs::exists(repo / "u[1].txt"));
    GG_CHECK(fs::exists(repo / "u1.txt"));
}

GG_TEST("staging", "restore and commit of the working tree: a file name with pattern characters means only that file")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    s.commitFile(repo, "a[1].txt", "one\n", "One");
    s.commitFile(repo, "a1.txt", "one\n", "Two");
    s.commitFile(repo, "a[1].txt", "two\n", "Three");
    s.write(repo, "a1.txt", "local\n");
    GG_REQUIRE(s.openRepository(repo));
    auto& actions = s.session()->actions();
    actions.restoreWorktree(s.revParse(repo, "HEAD~1"), {"a[1].txt"});
    s.settle();
    GG_CHECK_STR_EQ(s.read(repo, "a[1].txt"), "one\n");
    GG_CHECK_STR_EQ(s.read(repo, "a1.txt"), "local\n");
    // a1.txt stays staged and out of the commit; only the untracked b[1].txt goes in.
    s.git(repo, {"checkout", "-q", "HEAD", "--", "."});
    s.commitFile(repo, "b1.txt", "one\n", "Four");
    s.write(repo, "b1.txt", "staged\n");
    s.git(repo, {"add", "b1.txt"});
    s.write(repo, "b[1].txt", "new\n");
    actions.commitWorktree("Only the new file");
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"show", "--format=%s", "--name-only", "HEAD"}), "Only the new file\n\nb[1].txt");
    GG_CHECK_STR_EQ(xy(s, repo, "b1.txt"), "M.");
}

GG_TEST("staging", "unstage works before the first commit, also when the file changed after the stage")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    s.write(repo, "a.txt", "one\n");
    s.git(repo, {"add", "a.txt"});
    s.write(repo, "a.txt", "two\n");
    GG_REQUIRE(s.openRepository(repo));
    s.session()->actions().unstage({"a.txt"});
    s.settle();
    GG_CHECK(s.app.dialogs().current() == nullptr);
    GG_CHECK_STR_EQ(xy(s, repo, "a.txt"), "??");
    GG_CHECK_STR_EQ(s.read(repo, "a.txt"), "two\n");
}

} // namespace ggtest
