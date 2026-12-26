// Hunk and line staging, unstaging and discarding in the Diff panel (§4.5).
#include "panels/ChangesPanel.hpp"
#include "panels/DiffPanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"
#include "util/PatchBuilder.hpp"

#include "core/Readers.hpp"
#include <libgg/Git2.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace ggtest {

namespace {

std::string fileRef(Scenario& s, const char* group, const std::string& path)
{
    return s.child("//Changes", "##files") + "/" + group + "/" + path + "/###file_" + path;
}

std::string body(Scenario& s) { return s.child("//Diff", "##diff_body"); }

const ggui::core::DiffFile* diffFile(Scenario& s)
{
    const auto& d = s.session()->diff().diff();
    return d && !d->files.empty() ? &d->files[0] : nullptr;
}

// Waits until the Diff panel shows `path` from `group` with a fresh diff.
bool showFile(Scenario& s, const char* group, const std::string& path)
{
    if (!s.waitUntil([&] { return s.itemExists(fileRef(s, group, path).c_str()); }))
        return false;
    s.ctx->ItemClick(fileRef(s, group, path).c_str());
    s.showPanel("Diff");
    return s.waitUntil([&] {
        const auto* f = diffFile(s);
        const std::string g = group;
        const ggui::FileGroup expected = g == "Staged" ? ggui::FileGroup::Staged
            : g == "Untracked"                          ? ggui::FileGroup::Untracked
                                                        : ggui::FileGroup::Unstaged;
        return f && f->path() == path && s.session()->diff().file() && s.session()->diff().file()->group == expected;
    });
}

// The diff body only draws the rows in view: scroll it with the mouse wheel (from the top) until
// the row's gutter handle `item` is inside the area the test engine clicks without scrolling
// (the clip rect less the hover padding). An engine scroll of the body can lose the row.
void scrollToRow(Scenario& s, const std::string& item)
{
    const std::string ref = body(s) + "/" + item;
    ImGuiWindow* w = s.ctx->GetWindowByRef(body(s).c_str());
    if (!w)
        return;
    s.ctx->MouseMoveToPos(w->InnerRect.GetCenter());
    auto visible = [&] {
        if (!s.ctx->ItemExists(ref.c_str()))
            return false;
        const ImGuiTestItemInfo info = s.ctx->ItemInfo(ref.c_str());
        // The engine remembers rows it saw before a scroll: only one drawn on the last frame counts.
        if (info.TimestampMain < ImGui::GetFrameCount() - 1)
            return false;
        const float pad = ImGui::GetCurrentContext()->WindowsBorderHoverPadding + 1.0f;
        // The first row sits on the top edge: at the top of the list the engine cannot scroll it
        // away, so the padding matters there only once the list is scrolled.
        const float top = w->Scroll.y > 0.0f ? w->InnerClipRect.Min.y + pad : w->InnerClipRect.Min.y;
        return info.RectFull.Min.y >= top && info.RectFull.Max.y <= w->InnerClipRect.Max.y - pad;
    };
    // A wheel step scrolls on the frame after it: let each one land before looking.
    for (int i = 0; i < 40 && w->Scroll.y > 0.0f; ++i) {
        s.ctx->MouseWheelY(10.0f);
        s.ctx->Yield();
    }
    for (int i = 0; i < 400 && !visible() && w->Scroll.y < w->ScrollMax.y; ++i) {
        s.ctx->MouseWheelY(-1.0f);
        s.ctx->Yield();
    }
    s.ctx->Yield(2);
}

std::vector<std::string> linesOf(const std::string& text)
{
    std::vector<std::string> out;
    size_t start = 0;
    while (start < text.size()) {
        const auto nl = text.find('\n', start);
        const size_t end = nl == std::string::npos ? text.size() : nl + 1;
        out.push_back(text.substr(start, end - start));
        start = end;
    }
    return out;
}

std::string lineText(const ggui::core::DiffLine& l)
{
    return l.text + (l.noNewline ? "" : l.crlf ? "\r\n" : "\n");
}

// Independent model: the content that results from applying the selected changes of `file`
// forward to `oldText` (stage) or backward to `newText` (unstage / discard).
std::string applyModel(const ggui::core::DiffFile& file, const std::set<std::pair<int, int>>& selected,
    const std::string& base, bool reverse)
{
    const auto baseLines = linesOf(base);
    std::string out;
    size_t pos = 0; // next base line (0-based)
    for (size_t h = 0; h < file.hunks.size(); ++h) {
        const auto& hunk = file.hunks[h];
        int start = reverse ? hunk.newStart : hunk.oldStart;
        const int count = reverse ? hunk.newLines : hunk.oldLines;
        if (count == 0)
            ++start; // insertion after line `start`
        while (pos + 1 < static_cast<size_t>(start) && pos < baseLines.size())
            out += baseLines[pos++];
        for (size_t l = 0; l < hunk.lines.size(); ++l) {
            const auto& line = hunk.lines[l];
            const bool sel = selected.count({static_cast<int>(h), static_cast<int>(l)}) != 0;
            const char mine = reverse ? '+' : '-';   // lines that exist in the base
            const char other = reverse ? '-' : '+';  // lines that exist only on the other side
            if (line.origin == ' ') {
                out += baseLines[pos++];
            } else if (line.origin == mine) {
                if (!sel)
                    out += baseLines[pos];
                ++pos;
            } else if (line.origin == other && sel) {
                out += lineText(line);
            }
        }
    }
    while (pos < baseLines.size())
        out += baseLines[pos++];
    return out;
}

std::string randomWord(std::mt19937_64& rng)
{
    static const char* words[] = {"alpha", "beta", "gamma", "delta", "kappa", "omega", "sigma", "tau", "rho", "phi"};
    return words[rng() % 10] + std::to_string(rng() % 100);
}

} // namespace

GG_TEST("linestaging", "discard hunk needs a confirm")
{
    const fs::path repo = s.fixture(Recipe::Empty, "discardconfirm");
    std::string text;
    for (int i = 1; i <= 30; ++i)
        text += "line " + std::to_string(i) + "\n";
    s.commitFile(repo, "f.txt", text, "Base");
    std::string changed = text;
    changed.replace(changed.find("line 3\n"), 7, "LINE 3\n");
    s.write(repo, "f.txt", changed);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    ctx->ItemClick((body(s) + "/###discard_hunk_0").c_str());
    GG_REQUIRE(s.waitUntil([&] { const ggui::Form* f = s.app.dialogs().current(); return f && f->title == "Discard changes"; }));
    GG_CHECK_STR_EQ(s.read(repo, "f.txt"), changed);
    s.dialogButton("Discard changes", "Cancel");
    GG_CHECK_STR_EQ(s.read(repo, "f.txt"), changed);
    ctx->ItemClick((body(s) + "/###discard_hunk_0").c_str());
    s.dialogButton("Discard changes", "Discard");
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.waitUntil([&] { return s.read(repo, "f.txt") == text; }));
}

GG_TEST("linestaging", "hunk buttons sit in the gutter of the first change")
{
    const fs::path repo = s.fixture(Recipe::Empty, "hunkgutter");
    std::string text;
    for (int i = 1; i <= 30; ++i)
        text += "line " + std::to_string(i) + "\n";
    s.commitFile(repo, "f.txt", text, "Base");
    // Hunk 0 starts with an addition after line 3; hunk 1 starts with a removal of line 27.
    std::string changed = text;
    changed.replace(changed.find("line 27\n"), 8, "");
    changed.insert(changed.find("line 4\n"), "extra\n");
    s.write(repo, "f.txt", changed);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    const auto* file = diffFile(s);
    GG_REQUIRE(file->hunks.size() == 2);
    GG_REQUIRE(file->hunks[0].lines[3].origin == '+'); // 3 context lines, then the change
    GG_REQUIRE(file->hunks[1].lines[3].origin == '-');
    ctx->ScrollToItem((body(s) + "/###discard_hunk_0").c_str(), ImGuiAxis_Y);
    // Hunk 0 has no function context: row 3 is the first change, directly after context rows 0-2.
    const ImRect add = ctx->ItemInfo((body(s) + "/###line_3").c_str()).RectFull;
    const ImRect ctxLine = ctx->ItemInfo((body(s) + "/###line_2").c_str()).RectFull;
    GG_CHECK(std::abs(add.Min.y - ctxLine.Max.y) <= 1.0f); // no empty row in between
    for (const char* id : {"stage_hunk_0", "discard_hunk_0"}) {
        const ImRect b = ctx->ItemInfo((body(s) + "/###" + id).c_str()).RectFull;
        GG_CHECK(std::abs(b.Min.y - add.Min.y) <= 1.0f);
    }
    s.screenshot("gg160/hunk_added");
    // Hunk 1 starts with a removal: its buttons are on that line too, after the old number.
    ctx->ScrollToItem((body(s) + "/###hunk_1").c_str(), ImGuiAxis_Y);
    const ImRect handle = ctx->ItemInfo((body(s) + "/###hunk_1").c_str()).RectFull;
    for (const char* id : {"stage_hunk_1", "discard_hunk_1"}) {
        const ImRect b = ctx->ItemInfo((body(s) + "/###" + id).c_str()).RectFull;
        GG_CHECK(std::abs(b.Min.y - handle.Min.y) <= 1.0f);
        GG_CHECK(b.Max.x <= handle.Min.x + 1.0f);
    }
    s.screenshot("gg160/hunk_removed");
}

GG_TEST("linestaging", "a click on the hunk handle selects exactly the changed rows")
{
    const fs::path repo = s.fixture(Recipe::Empty, "hunkselect");
    std::string text;
    for (int i = 1; i <= 30; ++i)
        text += "line " + std::to_string(i) + "\n";
    s.commitFile(repo, "f.txt", text, "Base");
    std::string changed = text;
    changed.replace(changed.find("line 3\n"), 7, "LINE 3\n"); // hunk 0 starts with a removal
    s.write(repo, "f.txt", changed);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    GG_REQUIRE(diffFile(s)->hunks[0].lines[2].origin == '-');
    const std::string ref = body(s) + "/###hunk_0";
    ctx->ScrollToItem(ref.c_str(), ImGuiAxis_Y);
    ctx->Yield(2);
    ctx->ItemClick(ref.c_str());
    // Only the removed and the added line: no context line before or after them.
    std::string sel = s.session()->diff().selectedText();
    while (!sel.empty() && sel.back() == '\n')
        sel.pop_back();
    GG_CHECK_STR_EQ(sel, "line 3\nLINE 3");
}

GG_TEST("linestaging", "stage, discard and unstage hunks")
{
    const fs::path repo = s.fixture(Recipe::Empty, "hunks");
    std::string text;
    for (int i = 1; i <= 30; ++i)
        text += "line " + std::to_string(i) + "\n";
    s.commitFile(repo, "f.txt", text, "Base");
    std::string changed = text;
    changed.replace(changed.find("line 3\n"), 7, "LINE 3\n");
    changed.replace(changed.find("line 27\n"), 8, "LINE 27\n");
    s.write(repo, "f.txt", changed);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    GG_REQUIRE(diffFile(s)->hunks.size() == 2);
    // The first hunk has no function context, so it has no hunk row: rows 0-1 are context and
    // row 2 is the first change. Its buttons sit in the gutter of that line.
    {
        const ImRect button = ctx->ItemInfo((body(s) + "/###discard_hunk_0").c_str()).RectFull;
        const ImRect change = ctx->ItemInfo((body(s) + "/###line_2").c_str()).RectFull;
        GG_CHECK(std::abs(button.Min.y - change.Min.y) <= 1.0f);
    }
    // Stage the second hunk only.
    ctx->ItemClick((body(s) + "/###stage_hunk_1").c_str());
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"show", ":f.txt"}).find("LINE 27") != std::string::npos; }));
    s.settle();
    GG_CHECK(s.gitOut(repo, {"show", ":f.txt"}).find("LINE 3") == std::string::npos);
    // Discard the remaining (first) hunk from the working tree.
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    GG_REQUIRE(diffFile(s)->hunks.size() == 1);
    ctx->ItemClick((body(s) + "/###discard_hunk_0").c_str());
    s.dialogButton("Discard changes", "Discard");
    // Wait for git before reading the file: on Windows an open handle makes git's rewrite fail (also below).
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.waitUntil([&] { return s.read(repo, "f.txt").find("LINE 3") == std::string::npos; }));
    s.settle();
    GG_CHECK(s.read(repo, "f.txt").find("LINE 27") != std::string::npos);
    // Unstage the staged hunk.
    GG_REQUIRE(showFile(s, "Staged", "f.txt"));
    ctx->ItemClick((body(s) + "/###unstage_hunk_0").c_str());
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"diff", "--cached", "--name-only"}).empty(); }));
    s.settle();
}

GG_TEST("linestaging", "stage a hunk of a file with a space, a quote or a non-ASCII letter in its name")
{
    std::vector<std::string> names = {"with space.txt", "n\xC3\xA4me.txt"};
#ifndef _WIN32
    names.push_back("quo\"te.txt"); // a double quote is not valid in a Windows file name
#endif
    const fs::path repo = s.fixture(Recipe::Empty, "oddpaths");
    std::string text;
    for (int i = 1; i <= 30; ++i)
        text += "line " + std::to_string(i) + "\n";
    for (const auto& name : names)
        s.commitFile(repo, name, text, "Base " + name);
    std::string changed = text;
    changed.replace(changed.find("line 3\n"), 7, "LINE 3\n");
    changed.replace(changed.find("line 27\n"), 8, "LINE 27\n");
    GG_REQUIRE(s.openRepository(repo));
    for (const auto& name : names) {
        s.write(repo, name, changed);
        GG_REQUIRE(showFile(s, "Unstaged", name));
        GG_REQUIRE(diffFile(s)->hunks.size() == 2);
        ctx->ItemClick((body(s) + "/###stage_hunk_1").c_str());
        GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"show", ":" + name}).find("LINE 27") != std::string::npos; }));
        s.settle();
        GG_CHECK(s.gitOut(repo, {"show", ":" + name}).find("LINE 3") == std::string::npos);
        GG_CHECK(s.gitOut(repo, {"diff", "--cached", "--name-only", "-z"}) == name + std::string(1, '\0'));
        // Unstage and restore for the next name.
        s.git(repo, {"reset", "-q"});
        s.git(repo, {"checkout", "-q", "--", name});
        s.settle();
    }
}

GG_TEST("linestaging", "hunks from the context menu in the side-by-side view")
{
    const fs::path repo = s.fixture(Recipe::Empty, "hunks");
    std::string text;
    for (int i = 1; i <= 30; ++i)
        text += "line " + std::to_string(i) + "\n";
    s.commitFile(repo, "f.txt", text, "Base");
    std::string changed = text;
    changed.replace(changed.find("line 3\n"), 7, "LINE 3\n");
    changed.replace(changed.find("line 27\n"), 8, "LINE 27\n");
    s.write(repo, "f.txt", changed);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    const std::string left = s.child(body(s).c_str(), "##sbs_left");
    // Rows 0-1 are context, row 2 removes line 3 (the first hunk has no function context).
    s.contextMenu((left + "/###line_2").c_str(), "Stage hunk(s)");
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"show", ":f.txt"}).find("LINE 3") != std::string::npos; }));
    s.settle();
    GG_CHECK(s.gitOut(repo, {"show", ":f.txt"}).find("LINE 27") == std::string::npos);
    GG_REQUIRE(showFile(s, "Staged", "f.txt"));
    s.contextMenu((s.child(body(s).c_str(), "##sbs_left") + "/###line_2").c_str(), "Unstage hunk(s)");
    GG_CHECK(s.waitUntil([&] { return s.gitOut(repo, {"diff", "--cached", "--name-only"}).empty(); }));
    s.settle();
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    s.contextMenu((s.child(body(s).c_str(), "##sbs_left") + "/###line_2").c_str(), "Discard hunk(s)");
    s.dialogButton("Discard changes", "Discard");
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.waitUntil([&] { return s.read(repo, "f.txt").find("LINE 3") == std::string::npos; }));
    s.settle();
    GG_CHECK(s.read(repo, "f.txt").find("LINE 27") != std::string::npos);
    s.comboSelect("//Diff/##diff_view", "Unified");
}

GG_TEST("linestaging", "CRLF lines, missing final newline, new files")
{
    const fs::path repo = s.fixture(Recipe::TextEdgeCases);
    s.write(repo, "new.txt", "keep one\ndrop me\nkeep two\n");
    GG_REQUIRE(s.openRepository(repo));
    // CRLF: stage the whole change of crlf.txt; the index keeps the CRLF bytes.
    GG_REQUIRE(showFile(s, "Unstaged", "crlf.txt"));
    ctx->ItemClick((body(s) + "/###stage_hunk_0").c_str());
    GG_CHECK(s.waitUntil([&] { return s.git(repo, {"show", ":crlf.txt"}).out == "one\r\nTWO\r\nthree\r\n"; }));
    s.settle();
    // No final newline on both sides.
    GG_REQUIRE(showFile(s, "Unstaged", "noeol.txt"));
    ctx->ItemClick((body(s) + "/###stage_hunk_0").c_str());
    GG_CHECK(s.waitUntil([&] { return s.git(repo, {"show", ":noeol.txt"}).out == "no final newline, changed"; }));
    s.settle();
    // Discard one line of an untracked file (rows: 0..2 lines, no hunk row without function context).
    GG_REQUIRE(showFile(s, "Untracked", "new.txt"));
    ctx->ItemClick((body(s) + "/###line_1").c_str());
    s.contextMenu((body(s) + "/###line_1").c_str(), "Discard line(s)");
    s.dialogButton("Discard changes", "Discard");
    // Read the file once git is done with it: on Windows an open handle makes git's rewrite fail.
    GG_REQUIRE(s.waitIdle());
    GG_CHECK_STR_EQ(s.read(repo, "new.txt"), "keep one\nkeep two\n");
    s.settle();
    // Stage one line of it (a new file with only that line in the index).
    GG_REQUIRE(showFile(s, "Untracked", "new.txt"));
    ctx->ItemClick((body(s) + "/###line_0").c_str());
    s.contextMenu((body(s) + "/###line_0").c_str(), "Stage line(s)");
    GG_CHECK(s.waitUntil([&] { return s.gitMayFail(repo, {"show", ":new.txt"}).out == "keep one\n"; }));
    s.settle();
}

GG_TEST("linestaging", "a truncated diff offers no staging until it is loaded in full")
{
    const fs::path repo = s.fixture(Recipe::Empty, "truncated");
    std::string big;
    for (int i = 0; i < 25000; ++i)
        big += "big " + std::to_string(i) + "\n";
    s.write(repo, "big.txt", big);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Untracked", "big.txt"));
    GG_REQUIRE(diffFile(s) != nullptr);
    GG_CHECK(diffFile(s)->truncated);
    GG_CHECK(s.itemExists((body(s) + "/###hunk_0").c_str()));
    GG_CHECK(!s.itemExists((body(s) + "/###stage_hunk_0").c_str()));
    GG_CHECK(!s.itemExists((body(s) + "/###discard_hunk_0").c_str()));
    ctx->ItemClick("//Diff/Load full diff##load_full");
    GG_REQUIRE(s.waitUntil([&] { return diffFile(s) && !diffFile(s)->truncated; }, 60.0f));
    GG_CHECK(s.waitUntil([&] { return s.itemExists((body(s) + "/###stage_hunk_0").c_str()); }));
    GG_CHECK(s.itemExists((body(s) + "/###discard_hunk_0").c_str()));
}

GG_TEST("linestaging", "a line over the byte limit is collapsed, shows fast and offers no hunk staging")
{
    const fs::path repo = s.fixture(Recipe::Empty, "longline");
    const std::string mb5(5 * 1024 * 1024, 'x');
    s.commitFile(repo, "app.min.js", "head\n" + mb5 + "\ntail\n", "Base");
    const std::string changed = "head\n" + mb5 + "y\ntail\n";
    s.write(repo, "app.min.js", changed);
    GG_REQUIRE(s.openRepository(repo));
    const auto start = std::chrono::steady_clock::now();
    GG_REQUIRE(showFile(s, "Unstaged", "app.min.js"));
    // Wait for the cut diff and its first hunk: the checks below read the state without a wait.
    GG_REQUIRE(s.waitUntil([&] {
        return diffFile(s) && diffFile(s)->linesCut && s.itemExists((body(s) + "/###hunk_0").c_str());
    }));
    s.settle();
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    ctx->LogInfo("long line diff shown in %.2f s", secs);
    // A generous bound: the time of a 5 MB diff depends on the machine load.
    GG_CHECK(secs < 20.0);
    GG_REQUIRE(diffFile(s) != nullptr);
    GG_CHECK(diffFile(s)->linesCut);
    GG_CHECK(!diffFile(s)->truncated);
    bool marker = false;
    for (const auto& h : diffFile(s)->hunks)
        for (const auto& l : h.lines) {
            GG_CHECK(l.text.size() < 20100);
            marker = marker || l.text.find("bytes not shown]") != std::string::npos;
        }
    GG_CHECK(marker);
    GG_CHECK(s.itemExists((body(s) + "/###hunk_0").c_str()));
    GG_CHECK(!s.itemExists((body(s) + "/###stage_hunk_0").c_str()));
    GG_CHECK(!s.itemExists((body(s) + "/###discard_hunk_0").c_str()));
    GG_CHECK(!s.itemExists("//Diff/Load full diff##load_full")); // a full load shows no more
    // Staging the whole file from the file list uses the real content.
    s.contextMenu(fileRef(s, "Unstaged", "app.min.js").c_str(), "Stage");
    GG_CHECK(s.waitUntil([&] { return s.gitMayFail(repo, {"show", ":app.min.js"}).out == changed; }, 60.0f));
}

GG_TEST("linestaging", "randomized line staging matches the content model")
{
    auto& rng = s.rng();
    const fs::path repo = s.fixture(Recipe::Empty, "random");
    std::vector<std::string> lines;
    const int n = 60 + static_cast<int>(rng() % 20); // many separate hunks, so rounds 0-2 never run dry
    const bool crlf = rng() % 3 == 0;
    const std::string eol = crlf ? "\r\n" : "\n";
    for (int i = 0; i < n; ++i)
        lines.push_back(randomWord(rng) + eol);
    std::string original;
    for (const auto& l : lines)
        original += l;
    s.commitFile(repo, "r.txt", original, "Random base");
    // Random edits: replace, insert, delete.
    for (int e = 0; e < 12; ++e) {
        const size_t at = rng() % lines.size();
        switch (rng() % 3) {
        case 0: lines[at] = randomWord(rng) + eol; break;
        case 1: lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), randomWord(rng) + eol); break;
        default:
            if (lines.size() > 3)
                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(at));
        }
    }
    std::string modified;
    for (const auto& l : lines)
        modified += l;
    s.write(repo, "r.txt", modified);
    ctx->LogInfo("seed %llu: %d lines, crlf=%d", static_cast<unsigned long long>(s.seed()), n, crlf ? 1 : 0);
    GG_REQUIRE(s.openRepository(repo));
    int checkedRounds = 0;
    for (int round = 0; round < 4; ++round) {
        const bool unstage = round == 3;
        if (!showFile(s, unstage ? "Staged" : "Unstaged", "r.txt"))
            break;
        const ggui::core::DiffFile file = *diffFile(s);
        const std::string base = s.git(repo, {"show", ":r.txt"}).out;
        // Rows as the Diff panel lays them out: per hunk its lines, with the header row directly
        // above the first changed line.
        auto leadOf = [](const ggui::core::DiffHunk& hk) {
            size_t lead = 0;
            while (lead < hk.lines.size() && hk.lines[lead].origin == ' ')
                ++lead;
            return lead == hk.lines.size() ? size_t(0) : lead;
        };
        // The header row exists only when the hunk header has function context after the "@@".
        auto hasContext = [](const ggui::core::DiffHunk& hk) {
            const size_t close = hk.header.find("@@", 2);
            return close != std::string::npos && hk.header.find_first_not_of(" \t\r\n", close + 2) != std::string::npos;
        };
        std::vector<std::pair<int, int>> rows; // (hunk, line) with line = -1 for the header
        for (size_t h = 0; h < file.hunks.size(); ++h) {
            const size_t lead = leadOf(file.hunks[h]);
            for (size_t l = 0; l < file.hunks[h].lines.size(); ++l) {
                if (l == lead && hasContext(file.hunks[h]))
                    rows.emplace_back(static_cast<int>(h), -1);
                rows.emplace_back(static_cast<int>(h), static_cast<int>(l));
            }
        }
        // Find visual row indexes (gap rows come before hunks when context is expandable).
        std::vector<int> rowIndex;
        {
            int visual = 0;
            int prevNewEnd = 0;
            for (size_t h = 0; h < file.hunks.size(); ++h) {
                const auto& hk = file.hunks[h];
                const int newStart = hk.newLines == 0 ? hk.newStart + 1 : hk.newStart;
                if (file.newText && newStart - 1 >= prevNewEnd + 1)
                    ++visual; // gap row
                const size_t lead = leadOf(hk);
                for (size_t l = 0; l < hk.lines.size(); ++l) {
                    if (l == lead && hasContext(hk))
                        rowIndex.push_back(visual++);
                    rowIndex.push_back(visual++);
                }
                prevNewEnd = hk.newStart + hk.newLines - (hk.newLines == 0 ? 0 : 1);
            }
        }
        // Start on a header or a changed line, so a round does not select context only and skip.
        std::vector<size_t> starts;
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].second < 0 || file.hunks[static_cast<size_t>(rows[i].first)].lines[static_cast<size_t>(rows[i].second)].origin != ' ')
                starts.push_back(i);
        GG_REQUIRE(!starts.empty());
        size_t a = starts[rng() % starts.size()];
        size_t b = std::min(rows.size() - 1, a + rng() % 5);
        std::set<std::pair<int, int>> selected;
        bool changes = false;
        for (size_t i = a; i <= b; ++i) {
            const auto [h, l] = rows[i];
            const auto& hk = file.hunks[static_cast<size_t>(h)];
            if (l < 0) {
                for (size_t k = 0; k < hk.lines.size(); ++k)
                    if (hk.lines[k].origin != ' ') {
                        selected.emplace(h, static_cast<int>(k));
                        changes = true;
                    }
            } else {
                selected.emplace(h, l);
                changes = changes || hk.lines[static_cast<size_t>(l)].origin != ' ';
            }
        }
        if (!changes)
            continue;
        const std::string first = "###" + std::string(rows[a].second < 0 ? "hunkctx_" + std::to_string(rows[a].first)
                                                                        : "line_" + std::to_string(rowIndex[a]));
        const std::string last = "###" + std::string(rows[b].second < 0 ? "hunkctx_" + std::to_string(rows[b].first)
                                                                       : "line_" + std::to_string(rowIndex[b]));
        scrollToRow(s, first);
        ctx->ItemClick((body(s) + "/" + first).c_str());
        scrollToRow(s, last);
        ctx->KeyDown(ImGuiMod_Shift);
        ctx->ItemClick((body(s) + "/" + last).c_str());
        ctx->KeyUp(ImGuiMod_Shift);
        scrollToRow(s, first);
        std::string expected;
        if (unstage) {
            expected = applyModel(file, selected, base, true);
            s.contextMenu((body(s) + "/" + first).c_str(), "Unstage line(s)");
        } else {
            expected = applyModel(file, selected, base, false);
            s.contextMenu((body(s) + "/" + first).c_str(), "Stage line(s)");
        }
        const bool ok = s.waitUntil([&] { return s.git(repo, {"show", ":r.txt"}).out == expected; });
        if (!ok)
            ctx->LogError("round %d (seed %llu): index differs from the model", round,
                static_cast<unsigned long long>(s.seed()));
        GG_CHECK(ok);
        ++checkedRounds;
        s.settle();
    }
    // Skipped rounds must not let the test pass without a real check.
    GG_CHECK(checkedRounds >= 3);
    // The working tree never changes while staging.
    GG_CHECK(s.read(repo, "r.txt") == modified);
}

GG_TEST("linestaging", "eol: discarding a line of a CRLF working file (core.autocrlf) keeps the CRLF form")
{
    const fs::path repo = s.fixture(Recipe::Empty, "eol-discard");
    s.useAutocrlf(repo);
    s.commitFile(repo, "f.txt", "one\ntwo\nthree\n", "Add f");
    s.writeCrlf(repo, "f.txt", "one\ntwo\nNEW\nthree\n");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Unstaged", "f.txt"));
    // Rows: 0 "one", 1 "two", 2 "+NEW", 3 "three" (no hunk row without function context).
    ctx->ItemClick((body(s) + "/###line_2").c_str());
    s.contextMenu((body(s) + "/###line_2").c_str(), "Discard line(s)");
    s.dialogButton("Discard changes", "Discard");
    GG_REQUIRE(s.waitIdle());
    GG_CHECK(s.waitUntil([&] { return s.read(repo, "f.txt") == "one\r\ntwo\r\nthree\r\n"; }));
    s.settle();
    GG_CHECK(s.gitOut(repo, {"diff", "--stat"}).empty());
}

namespace {

// The lines without their ends, for a comparison that ignores only a missing final newline.
std::string joined(const std::vector<std::string>& lines)
{
    std::string out;
    for (const auto& l : lines)
        out += l + "\n";
    return out;
}

} // namespace

GG_TEST("linestaging", "every selection of lines gives a patch that git takes, with and without a final newline")
{
    using namespace ggui::core;
    const fs::path repo = s.fixture(Recipe::Empty, "subsets");
    const std::vector<std::pair<std::string, std::string>> cases = {
        {"a\nb", "a\nb\nc"}, {"a\nb", "a\nb\nc\n"}, {"a\nb\n", "a\nb"}, {"a\nb\nc", "a\nb"}, {"a\nb", "a\nx\ny"},
        {"a\nb\n", "a\nx"}, {"a\nb\nc", "x\nb\nz\nq\n"}, {"b", "a\nb"},
    };
    int checked = 0;
    for (size_t c = 0; c < cases.size(); ++c) {
        const std::string name = "f" + std::to_string(c) + ".txt";
        s.commitFile(repo, name, cases[c].first, "case");
        s.write(repo, name, cases[c].second);
        const auto handle = gg::git2::openRepository(repo);
        DiffQuery q;
        q.kind = DiffKind::Unstaged;
        q.path = name;
        const DiffPtr diff = readDiff(handle.get(), q, gg::CancelToken::none());
        GG_REQUIRE(diff && diff->files.size() == 1 && diff->files[0].hunks.size() == 1);
        const DiffFile& file = diff->files[0];
        const auto& lines = file.hunks[0].lines;
        std::vector<int> changed;
        for (size_t l = 0; l < lines.size(); ++l)
            if (lines[l].origin == '+' || lines[l].origin == '-')
                changed.push_back(static_cast<int>(l));
        for (unsigned mask = 1; mask < (1u << changed.size()); ++mask) {
            ggui::LineSet selected;
            for (size_t i = 0; i < changed.size(); ++i)
                if (mask & (1u << i))
                    selected.emplace(0, changed[i]);
            for (const bool reverse : {false, true}) {
                const std::string& base = reverse ? cases[c].second : cases[c].first;
                s.write(repo, "base.tmp", base);
                const std::string blob = s.gitOut(repo, {"hash-object", "-w", "--no-filters", "base.tmp"});
                s.git(repo, {"update-index", "--cacheinfo", "100644," + blob + "," + name});
                std::vector<std::string> args{"apply", "--whitespace=nowarn", "--cached"};
                if (reverse)
                    args.emplace_back("-R");
                args.emplace_back("-");
                const std::string patch = ggui::buildPatch(file, selected, reverse);
                const auto r = s.gitMayFail(repo, args, patch);
                std::string got = s.git(repo, {"show", ":" + name}).out;
                if (!got.empty() && got.back() != '\n')
                    got += '\n';
                // "b" without a newline -> "b": the '-' and the '+' are one change (PatchBuilder.cpp).
                for (size_t l = 0; l < lines.size(); ++l)
                    for (size_t k = l + 1; k < lines.size() && lines[l].origin == '-' && lines[l].noNewline; ++k)
                        if (lines[k].text == lines[l].text && !lines[k].noNewline) {
                            const std::pair<int, int> removed(0, static_cast<int>(l)), again(0, static_cast<int>(k));
                            if (selected.count(removed) || selected.count(again))
                                selected.insert({removed, again});
                        }
                std::vector<std::string> want;
                for (size_t l = 0; l < lines.size(); ++l) {
                    const bool sel = selected.count({0, static_cast<int>(l)}) != 0;
                    const char o = lines[l].origin;
                    if (o == ' ' || (o == '+' && sel != reverse) || (o == '-' && sel == reverse))
                        want.push_back(lines[l].text);
                }
                const bool ok = r.ok() && got == joined(want);
                if (!ok)
                    ctx->LogError("case %d mask %u reverse %d: %s\n%s\ngot:\n%s", static_cast<int>(c), mask, reverse ? 1 : 0,
                        r.err.c_str(), patch.c_str(), got.c_str());
                GG_CHECK(ok);
                ++checked;
            }
        }
        s.git(repo, {"reset", "-q", "--hard"});
    }
    GG_CHECK(checked > 40);
}

GG_TEST("linestaging", "one line of a renamed file: unstage keeps the rename")
{
    using namespace ggui::core;
    const fs::path repo = s.fixture(Recipe::Empty, "rename-line");
    const std::string old = "1\n2\n3\n4\n5\n6\n7\n8\n9\n";
    s.commitFile(repo, "old.txt", old, "base");
    s.git(repo, {"mv", "old.txt", "new.txt"});
    s.write(repo, "new.txt", old + "10\n11\n");
    s.git(repo, {"add", "new.txt"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(showFile(s, "Staged", "new.txt"));
    const DiffFile file = *diffFile(s);
    GG_REQUIRE(!file.hunks.empty());
    int line = -1;
    for (size_t l = 0; l < file.hunks[0].lines.size(); ++l)
        if (file.hunks[0].lines[l].text == "11")
            line = static_cast<int>(l);
    GG_REQUIRE(line >= 0);
    s.session()->actions().applyPatch("unstage a line", ggui::buildPatch(file, {{0, line}}, true), true, true);
    s.settle();
    GG_CHECK_STR_EQ(s.gitOut(repo, {"ls-files"}), "new.txt");
    GG_CHECK(s.git(repo, {"show", ":new.txt"}).out == old + "10\n");
}

} // namespace ggtest
