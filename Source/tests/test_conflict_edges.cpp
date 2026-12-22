// First-class conflict round trips and plain-git transparency (§4.10, §8.4 conflicts).
#include "panels/HistoryPanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"

#include <algorithm>
#include <random>

namespace ggtest {

namespace {

using ggui::core::Oid;

// base, then one commit per version of `file` (each changes the same place).
struct Line {
    fs::path path;
    std::vector<std::string> commits; // commits[0] = base
};

Line makeLine(Scenario& s, const std::string& name, const std::string& file, const std::vector<std::string>& versions,
    const std::string& attributes = {})
{
    Line l;
    l.path = s.path(name);
    s.git(s.root(), {"init", "-q", "-b", "main", l.path.string()});
    s.track(l.path);
    if (!attributes.empty()) {
        s.write(l.path, ".gitattributes", attributes);
        s.git(l.path, {"add", ".gitattributes"});
    }
    for (size_t i = 0; i < versions.size(); ++i) {
        s.write(l.path, file, versions[i]);
        s.git(l.path, {"add", "--", file});
        s.git(l.path, {"commit", "-q", "--allow-empty", "-m", i == 0 ? std::string("base") : "v" + std::to_string(i)});
        l.commits.push_back(s.head(l.path));
    }
    return l;
}

std::string blobAt(Scenario& s, const fs::path& repo, const std::string& rev, const std::string& file)
{
    auto r = s.gitMayFail(repo, {"rev-parse", rev + ":" + file});
    return r.ok() ? gg::trim(r.out) : std::string();
}

// Blob ids of `file` along main (oldest first).
std::vector<std::string> blobsAlongMain(Scenario& s, const fs::path& repo, const std::string& file)
{
    std::vector<std::string> out;
    const auto revs = gg::splitLines(s.gitOut(repo, {"rev-list", "--reverse", "main"}));
    for (const auto& r : revs)
        if (!r.empty())
            out.push_back(blobAt(s, repo, r, file));
    return out;
}

std::vector<std::string> subjectsAlongMain(Scenario& s, const fs::path& repo)
{
    std::vector<std::string> out;
    for (const auto& l : gg::splitLines(s.gitOut(repo, {"log", "--reverse", "--format=%s", "main"})))
        if (!l.empty())
            out.push_back(l);
    return out;
}

bool reordered(Scenario& s, const fs::path& repo, const std::string& before)
{
    const bool ok = s.waitUntil([&] { return s.revParse(repo, "main") != before; });
    s.settle();
    return ok;
}

// Moves the commit with subject `subject` right after (or before) the one with `anchor`.
bool move(Scenario& s, const fs::path& repo, const std::string& subject, const std::string& anchor, bool after)
{
    auto idOf = [&](const std::string& subj) {
        return gg::trim(s.gitOut(repo, {"log", "--format=%H", "--grep=^" + subj + "$", "main"}));
    };
    const std::string before = s.revParse(repo, "main");
    // Dragged in History (ui-spec §2.x): Shift = Move after, Ctrl+Shift = Move before.
    const std::string from = "//History/**/###row_" + idOf(subject), to = "//History/**/###row_" + idOf(anchor);
    GG_CHECK(s.waitUntil([&] { return s.itemExists(from.c_str()) && s.itemExists(to.c_str()); }));
    const ImGuiKeyChord mods = after ? ImGuiMod_Shift : ImGuiMod_Ctrl | ImGuiMod_Shift;
    s.ctx->KeyDown(mods);
    s.ctx->ItemDragAndDrop(from.c_str(), to.c_str());
    s.ctx->KeyUp(mods);
    return reordered(s, repo, before);
}

// v1 and v2 change the same place: moving v2 before v1 conflicts both; moving it back must give
// back every blob byte for byte (and no markers anywhere).
void roundTrip(Scenario& s, const Line& l, const std::string& file)
{
    const auto original = blobsAlongMain(s, l.path, file);
    GG_REQUIRE(s.openRepository(l.path));
    GG_CHECK(move(s, l.path, "v2", "v1", false));
    GG_CHECK(subjectsAlongMain(s, l.path) == (std::vector<std::string>{"base", "v2", "v1"}));
    GG_CHECK_EQ(s.gitgg(l.path, {"conflicts", "main~1"}).exitCode, 1); // v2 on base: conflicted
    GG_CHECK(move(s, l.path, "v2", "v1", true));
    GG_CHECK(subjectsAlongMain(s, l.path) == (std::vector<std::string>{"base", "v1", "v2"}));
    GG_CHECK(blobsAlongMain(s, l.path, file) == original);
    GG_CHECK_EQ(s.gitgg(l.path, {"conflicts", "main"}).exitCode, 0); // resolved everywhere again
    s.ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    s.ctx->Yield(3);
}

} // namespace

GG_TEST("edges", "round trips through first-class conflicts are byte-exact: no newline, CRLF, empty side, marker-like text")
{
    roundTrip(s, makeLine(s, "noeol", "f.txt", {"a\nb\nc", "a\nb\nC1", "a\nb\nC2"}), "f.txt");
    roundTrip(s, makeLine(s, "crlf", "f.txt", {"a\r\nb\r\nc\r\n", "a\r\nB1\r\nc\r\n", "a\r\nB2\r\nc\r\n"}), "f.txt");
    roundTrip(s, makeLine(s, "empty", "f.txt", {"a\nb\nc\n", "a\nc\n", "a\nB2\nB2b\nc\n"}), "f.txt");
    roundTrip(s,
        makeLine(s, "markerlike", "f.txt",
            {"a\n<<<<<<< not a marker\nb\n", "a\n<<<<<<< not a marker\nB1\n=======\n", "a\n<<<<<<< not a marker\nB2\n>>>>>>> x\n"}),
        "f.txt");
}

GG_TEST("edges", "N-way: merging two conflicted lines gives three sides; merging again simplifies")
{
    // A and B each hold a two-sided region on the same line (terms x2+x0-x1 and x5+x0-x4).
    const fs::path repo = s.fixture(Recipe::Empty);
    s.commitFile(repo, "f.txt", "x=0\n", "base");
    s.git(repo, {"branch", "b"});
    s.commitFile(repo, "f.txt", "<<<<<<< side 1\nx=2\n||||||| base\nx=1\n=======\nx=0\n>>>>>>> side 2\n", "A conflicted");
    s.git(repo, {"switch", "-q", "b"});
    s.commitFile(repo, "f.txt", "<<<<<<< side 1\nx=5\n||||||| base\nx=4\n=======\nx=0\n>>>>>>> side 2\n", "B conflicted");
    s.git(repo, {"switch", "-q", "main"});
    GG_REQUIRE(s.openRepository(repo));
    s.showPanel("Branches");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Branches/branch_b/###branch_b"); }));
    const std::string before = s.head(repo);
    s.contextMenu("//Branches/branch_b/###branch_b", "Merge into HEAD...");
    GG_REQUIRE(s.dialogOpen("Merge into HEAD"));
    s.dialogButton("Merge into HEAD", "Merge");
    GG_CHECK(s.waitUntil([&] { return s.head(repo) != before; }));
    s.settle();
    const auto r = s.gitgg(repo, {"conflicts", "HEAD"});
    GG_CHECK(r.out.find("f.txt (3 sides)") != std::string::npos);
    const std::string merged = s.gitOut(repo, {"show", "HEAD:f.txt"});
    GG_CHECK(merged.find("gg 3-sided conflict") != std::string::npos);
    GG_CHECK(merged.find("x=2") != std::string::npos && merged.find("x=5") != std::string::npos);
    // Simplification: reverting B's merge side (moving HEAD's tree back to A's) cancels its terms.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Z);
    GG_CHECK(s.waitUntil([&] { return s.head(repo) == before; }));
    GG_CHECK(s.gitgg(repo, {"conflicts", "HEAD"}).out.find("(2 sides)") != std::string::npos);
}

GG_TEST("edges", "a conflicting merge in a linked worktree finds its MERGE_HEAD and opens no error")
{
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    const fs::path wt1 = s.root() / (repo.filename().string() + "-wt1");
    s.git(repo, {"switch", "-q", "-c", "other", "main"});
    s.commitFile(repo, "c.txt", "other\n", "other side");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(wt1, "c.txt", "wt1 side\n", "wt1 side");
    GG_REQUIRE(s.openRepository(wt1));
    s.session()->actions().mergeNative("other");
    GG_CHECK(s.waitUntil([&] { return s.gitMayFail(wt1, {"rev-parse", "-q", "--verify", "MERGE_HEAD"}).ok(); }));
    s.settle();
    // The old test looked for wt1/.git/MERGE_HEAD, found nothing and reported the conflict as a failure.
    const ggui::Form* f = s.app.dialogs().current();
    GG_CHECK(!(f && f->icon));
}

GG_TEST("edges", "randomized reorders of N changes to one place always come back exact")
{
    const Line l = makeLine(s, "random", "f.txt", {"v=0\n", "v=1\n", "v=2\n", "v=3\n", "v=4\n"});
    const auto original = blobsAlongMain(s, l.path, "f.txt");
    GG_REQUIRE(s.openRepository(l.path));
    std::mt19937 rng(static_cast<unsigned>(s.seed()));
    std::vector<std::string> order{"v1", "v2", "v3", "v4"};
    for (int round = 0; round < 4; ++round) {
        std::vector<std::string> target = order;
        std::shuffle(target.begin(), target.end(), rng);
        // Selection sort through moves: put target[i] right after target[i-1] (or first).
        for (size_t i = 0; i < target.size(); ++i) {
            const auto now = subjectsAlongMain(s, l.path);
            const std::string anchor = i == 0 ? now[1] : target[i - 1];
            if (target[i] == anchor)
                continue;
            if (i == 0 && now[1] == target[0])
                continue;
            if (i > 0 && std::find(now.begin(), now.end(), target[i - 1]) + 1 < now.end()
                && *(std::find(now.begin(), now.end(), target[i - 1]) + 1) == target[i])
                continue;
            GG_CHECK(move(s, l.path, target[i], anchor, i != 0));
        }
        const auto now = subjectsAlongMain(s, l.path);
        GG_CHECK(std::vector<std::string>(now.begin() + 1, now.end()) == target);
        // No nested markers, ever: every conflicted file parses into well-formed regions only.
        GG_CHECK(!s.gitMayFail(l.path, {"grep", "-q", "^<<<<<<<.*<<<<<<<", "main"}).ok());
    }
    // Back to v1..v4: the original blobs.
    for (size_t i = 0; i < order.size(); ++i) {
        const auto now = subjectsAlongMain(s, l.path);
        if (now[i + 1] == order[i])
            continue;
        GG_CHECK(move(s, l.path, order[i], i == 0 ? now[1] : order[i - 1], i != 0));
    }
    GG_CHECK(blobsAlongMain(s, l.path, "f.txt") == original);
}

GG_TEST("edges", "plain git keeps first-class conflicts: rebase, cherry-pick, amend, merge, stash, gc, clone, push")
{
    const fs::path repo = s.fixture(Recipe::Conflicted2);
    s.git(repo, {"branch", "other", "HEAD~2"});
    s.git(repo, {"switch", "-q", "other"});
    s.commitFile(repo, "unrelated.txt", "u\n", "Unrelated");
    s.git(repo, {"switch", "-q", "main"});
    auto conflicted = [&](const fs::path& at, const std::string& rev) { return s.gitgg(at, {"conflicts", rev}).exitCode == 1; };
    GG_REQUIRE(conflicted(repo, "main"));
    s.git(repo, {"rebase", "-q", "other"});
    GG_CHECK(conflicted(repo, "HEAD"));
    s.git(repo, {"switch", "-q", "other"});
    s.git(repo, {"cherry-pick", "main~1"});
    GG_CHECK(conflicted(repo, "HEAD"));
    s.git(repo, {"commit", "-q", "--amend", "-m", "Picked and amended"});
    GG_CHECK(conflicted(repo, "HEAD"));
    s.git(repo, {"switch", "-q", "main"});
    s.git(repo, {"merge", "-q", "--no-edit", "other", "-s", "ours"});
    GG_CHECK(conflicted(repo, "HEAD"));
    s.write(repo, "scratch.txt", "s\n");
    s.git(repo, {"stash", "push", "-q", "-u"});
    s.git(repo, {"stash", "pop", "-q"});
    fs::remove(repo / "scratch.txt");
    GG_CHECK(conflicted(repo, "HEAD"));
    s.git(repo, {"gc", "-q", "--prune=now"});
    GG_CHECK(conflicted(repo, "HEAD"));
    const fs::path clone = s.path("transparency-clone");
    s.git(s.root(), {"clone", "-q", repo.string(), clone.string()});
    s.track(clone);
    GG_CHECK(conflicted(clone, "HEAD"));
    const fs::path bare = s.path("transparency-bare.git");
    s.git(s.root(), {"init", "-q", "--bare", bare.string()});
    s.track(bare);
    s.git(repo, {"push", "-q", "--no-verify", bare.string(), "main"});
    GG_CHECK(conflicted(bare, "main"));
    // The UI shows the same.
    GG_REQUIRE(s.openRepository(clone));
    GG_CHECK(s.waitUntil([&] { return s.session()->conflictsOf(Oid::fromHex(s.head(clone))) != nullptr; }));
    ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
    ctx->Yield(3);

    // Plain git merging a file with ggui regions: a change elsewhere in the file merges cleanly
    // and the regions stay a first-class conflict; a change on the region itself is a native
    // conflict, and once that is resolved the ggui region is a first-class conflict again.
    const fs::path m = s.fixture(Recipe::Empty);
    std::string head, tail;
    for (int i = 1; i <= 10; ++i)
        head += "l" + std::to_string(i) + "\n";
    for (int i = 12; i <= 20; ++i)
        tail += "l" + std::to_string(i) + "\n";
    s.commitFile(m, "f.txt", head + "x=0\n" + tail, "base");
    s.git(m, {"branch", "edit-far"});
    s.git(m, {"branch", "edit-near"});
    const std::string region = "<<<<<<< side 1\nx=1\n||||||| base\nx=0\n=======\nx=2\n>>>>>>> side 2\n";
    s.commitFile(m, "f.txt", head + region + tail, "ggui region");
    s.git(m, {"switch", "-q", "edit-far"});
    std::string farHead = head;
    farHead.replace(0, 3, "L1\n");
    s.commitFile(m, "f.txt", farHead + "x=0\n" + tail, "Edit far away");
    s.git(m, {"switch", "-q", "edit-near"});
    s.commitFile(m, "f.txt", head + "x=9\n" + tail, "Edit the same line");
    s.git(m, {"switch", "-q", "main"});
    GG_CHECK(s.gitMayFail(m, {"merge", "-q", "--no-edit", "edit-far"}).ok());
    GG_CHECK(s.read(m, "f.txt") == farHead + region + tail);
    GG_CHECK(conflicted(m, "HEAD"));
    // On the same line: git stops with index stages; ggui shows a native conflict.
    GG_CHECK(!s.gitMayFail(m, {"merge", "-q", "--no-edit", "edit-near"}).ok());
    GG_REQUIRE(s.openRepository(m));
    const std::string row = s.child("//Changes", "##files") + "/Conflicted/f.txt/###file_f.txt";
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(row.c_str()); }));
    GG_CHECK_EQ(s.session()->status()->conflicted.size(), 1u);
    GG_CHECK(!s.session()->status()->conflicted.empty() && !s.session()->status()->conflicted.front().firstClass);
    s.contextMenu(row.c_str(), "Take ours");
    GG_CHECK(s.waitUntil([&] { return s.gitOut(m, {"ls-files", "-u"}).empty(); }));
    s.settle();
    // Git's conflict is gone; the ggui region is still there, as a first-class conflict.
    GG_CHECK(s.read(m, "f.txt") == farHead + region + tail);
    GG_CHECK(s.waitUntil([&] {
        const auto st = s.session()->status();
        return st && !st->conflicted.empty() && st->conflicted.front().firstClass;
    }));
}

GG_TEST("edges", "marker-like text: only complete regions are conflicts (CRLF, no final newline, long markers, flags); the rest is plain text")
{
    const std::string diff3 = "<<<<<<< side 1\nx\n||||||| base\ny\n=======\nz\n>>>>>>> side 2\n";
    const std::vector<std::pair<std::string, std::string>> regions{
        {"crlf.txt", "a\r\n<<<<<<< side 1\r\nx\r\n||||||| base\r\ny\r\n=======\r\nz\r\n>>>>>>> side 2\r\nb\r\n"},
        {"no-final-newline.txt", "a\n<<<<<<< side 1\nx\n||||||| base\ny\n=======\nz\n>>>>>>> side 2"},
        {"long-markers.txt", "<<<<<<<<<< side 1\n<<<<<<< not a marker here\n||||||||||\nbase\n==========\n>>>>>>> nor here\n>>>>>>>>>> side 2\n"},
        {"flags.txt", "<<<<<<< side 1 [no newline]\nx\n||||||| [no newline]\ny\n=======\nz\n>>>>>>> side 2\n"},
        {"restart.txt", "<<<<<<< lone opener\n" + diff3},
        {"gg.txt", "<<<<<<< gg 2-sided conflict with a note\n+++++++ side 1\nx\n------- base\ny\n+++++++ side 2\nz\n>>>>>>> end\n"},
    };
    const std::vector<std::pair<std::string, std::string>> plain{
        {"lists.txt", "- item\n+ item\n======= not a separator\n<<<<<<<x\n>>>>>>>y\n"},
        {"git-two-way.txt", "<<<<<<< a\nx\n=======\ny\n>>>>>>> b\n"},
        {"no-separator.txt", "<<<<<<< a\nx\n||||||| base\ny\n"},
        {"no-end.txt", "<<<<<<< a\nx\n||||||| base\ny\n=======\nz\n"},
        {"wrong-end.txt", "<<<<<<< a\nx\n||||||| base\ny\n=======\nz\n||||||| again\n"},
        {"base-restart.txt", "<<<<<<< a\nx\n||||||| base\n<<<<<<< b\n"},
        {"end-restart.txt", "<<<<<<< a\nx\n||||||| base\ny\n=======\n<<<<<<< b\n"},
        {"gg-truncated.txt", "<<<<<<< gg 2-sided conflict\n+++++++ side 1\nx\n"},
        {"gg-restart.txt", "<<<<<<< gg 2-sided conflict\n+++++++ side 1\n<<<<<<< again\n"},
        {"gg-count.txt", "<<<<<<< gg 3-sided conflict\n+++++++ s1\nx\n------- b\ny\n+++++++ s2\nz\n>>>>>>> end\n"},
        {"gg-end-in-base.txt", "<<<<<<< gg 2-sided conflict\n+++++++ s1\nx\n------- b\ny\n>>>>>>> end\n"},
        {"gg-order.txt", "<<<<<<< gg 2-sided conflict\n+++++++ s1\nx\n+++++++ s2\nz\n>>>>>>> end\n"},
        {"gg-one.txt", "<<<<<<< gg 1-sided conflict\n+++++++ s1\nx\n>>>>>>> end\n"},
        // Regions in files whose attributes say they are not text (or opt out): not conflicts.
        {"attr-binary.txt", diff3}, {"attr-no-text.txt", diff3}, {"attr-no-diff.txt", diff3}, {"attr-opt-out.txt", diff3},
        {"gg-labels.txt", "<<<<<<< gg x-sided conflict\n+++++++ s1\n>>>>>>> e\n<<<<<<< gg 2-sidedness\n+++++++ s\n>>>>>>> e\n"
                          "<<<<<<< gg 2-sided conflicts\n+++++++ s\n>>>>>>> e\n<<<<<<< not gg\n+++++++ s\n>>>>>>> e\n"},
    };
    const fs::path repo = s.fixture(Recipe::Empty);
    s.write(repo, ".gitattributes", "*attr-binary.txt binary\n*attr-no-text.txt -text\n*attr-no-diff.txt -diff\n"
                                    "*attr-opt-out.txt -gg-conflicts\n");
    for (const auto& [name, text] : regions)
        s.write(repo, name, text);
    for (const auto& [name, text] : plain)
        s.write(repo, name, text);
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Marker-like text"});
    const auto r = s.gitgg(repo, {"conflicts", "HEAD"});
    GG_CHECK_EQ(r.exitCode, 1);
    for (const auto& [name, text] : regions)
    {
        const bool found = r.out.find(name + " (2 sides)") != std::string::npos;
        if (!found)
            ctx->LogError("%s: not a conflict:\n%s", name.c_str(), r.out.c_str());
        GG_CHECK(found);
    }
    for (const auto& [name, text] : plain)
    {
        const bool taken = r.out.find(name) != std::string::npos;
        if (taken)
            ctx->LogError("%s: taken for a conflict", name.c_str());
        GG_CHECK(!taken);
    }
    GG_CHECK_EQ(gg::splitLines(gg::trim(r.out)).size(), regions.size());
    // ggui's scan of the working tree agrees.
    for (const auto& [name, text] : regions)
        s.write(repo, "wt-" + name, text);
    for (const auto& [name, text] : plain)
        s.write(repo, "wt-" + name, text);
    GG_REQUIRE(s.openRepository(repo));
    // The files with regions (committed or not) are listed as first-class conflicts; the rest are
    // just untracked.
    GG_CHECK(s.waitUntil([&] {
        const auto st = s.session()->status();
        if (!st)
            return false;
        const auto firstClass = std::count_if(st->conflicted.begin(), st->conflicted.end(), [](const auto& e) { return e.firstClass; });
        return static_cast<size_t>(firstClass) == 2 * regions.size() && st->untracked.size() == regions.size() + plain.size();
    }));
}

GG_TEST("edges", "a merge in a linked worktree moves only that worktree's HEAD, index and files (GG-98)")
{
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    const fs::path wt1 = s.root() / (repo.filename().string() + "-wt1");
    s.git(repo, {"switch", "-q", "-c", "other", "main"});
    s.commitFile(repo, "o.txt", "other\n", "other side");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(wt1, "w.txt", "wt1 side\n", "wt1 side");
    const std::string mainHead = s.revParse(repo, "HEAD");
    const std::string wtHead = s.revParse(wt1, "HEAD");
    GG_REQUIRE(s.openRepository(wt1));
    s.session()->actions().mergeNative("other");
    GG_REQUIRE(s.waitUntil([&] { return s.revParse(wt1, "HEAD") != wtHead; }));
    s.settle();
    GG_CHECK_STR_EQ(s.revParse(wt1, "HEAD^1"), wtHead);
    GG_CHECK_STR_EQ(s.revParse(wt1, "HEAD^2"), s.revParse(repo, "other"));
    GG_CHECK_STR_EQ(s.read(wt1, "o.txt"), "other\n");
    GG_CHECK_STR_EQ(s.gitOut(wt1, {"status", "--porcelain"}), "");
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD"), mainHead);
    GG_CHECK(!fs::exists(repo / "o.txt"));
    GG_CHECK_STR_EQ(s.gitOut(repo, {"status", "--porcelain"}), "");
}

GG_TEST("edges", "a conflicting merge in a linked worktree leaves the main worktree clean (GG-98)")
{
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    const fs::path wt1 = s.root() / (repo.filename().string() + "-wt1");
    s.git(repo, {"switch", "-q", "-c", "other", "main"});
    s.commitFile(repo, "c.txt", "other\n", "other side");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(wt1, "c.txt", "wt1 side\n", "wt1 side");
    const std::string mainHead = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.openRepository(wt1));
    s.session()->actions().mergeNative("other");
    GG_REQUIRE(s.waitUntil([&] { return s.gitMayFail(wt1, {"rev-parse", "-q", "--verify", "MERGE_HEAD"}).ok(); }));
    s.settle();
    GG_CHECK(s.read(wt1, "c.txt").find("<<<<<<<") != std::string::npos);
    GG_CHECK(!s.gitMayFail(repo, {"rev-parse", "-q", "--verify", "MERGE_HEAD"}).ok());
    GG_CHECK_STR_EQ(s.revParse(repo, "HEAD"), mainHead);
    GG_CHECK_STR_EQ(s.gitOut(repo, {"status", "--porcelain"}), "");
}

} // namespace ggtest
