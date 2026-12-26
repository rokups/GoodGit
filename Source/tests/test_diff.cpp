// Diff panel (§4.5).
#include "core/Readers.hpp"
#include "panels/BlamePanel.hpp"
#include "panels/ChangesPanel.hpp"
#include "panels/DiffPanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "tests/Harness.hpp"

#include <IconsMaterialSymbols.h>
#include <algorithm>
#include <chrono>
#include <libgg/Git2.hpp>
#include <spdlog/spdlog.h>

namespace ggtest {

namespace {

std::string numbered(int n, int changedA = -1, int changedB = -1)
{
    std::string s;
    for (int i = 1; i <= n; ++i)
        s += (i == changedA || i == changedB) ? "int line" + std::to_string(i) + " = 1; // changed\n"
                                              : "int line" + std::to_string(i) + " = 0;\n";
    return s;
}

// Lines that differ between files, so no rename or copy is found by accident.
std::string tagged(const std::string& tag, int n, int changedA = -1, int changedB = -1)
{
    std::string s;
    for (int i = 1; i <= n; ++i)
        s += tag + " line " + std::to_string(i) + ((i == changedA || i == changedB) ? " changed\n" : "\n");
    return s;
}

std::string pngHeader(int w, int h)
{
    std::string p("\x89PNG\r\n\x1a\n", 8);
    p += std::string("\0\0\0\x0dIHDR", 8);
    auto be32 = [&](int v) {
        p.push_back(static_cast<char>((v >> 24) & 0xff));
        p.push_back(static_cast<char>((v >> 16) & 0xff));
        p.push_back(static_cast<char>((v >> 8) & 0xff));
        p.push_back(static_cast<char>(v & 0xff));
    };
    be32(w);
    be32(h);
    p += std::string("\x08\x06\0\0\0", 5);
    p += std::string(16, '\0');
    return p;
}

struct DiffRepo {
    fs::path path;
    std::string base, change;
};

// Base commit and a commit that changes several kinds of files.
DiffRepo makeRepo(Scenario& s)
{
    DiffRepo r;
    r.path = s.fixture(Recipe::Empty, "diffs");
    s.write(r.path, "code.cpp", numbered(40));
    s.write(r.path, "ws.txt", "a b\n");
    s.write(r.path, "blob.bin", std::string("\0\1\2\3", 4));
    s.write(r.path, "pic.png", pngHeader(1, 1));
    s.write(r.path, "script.sh", "#!/bin/sh\necho hi\n");
    s.write(r.path, "old.txt", "rename me\nline two\nline three\nline four\n");
    std::string big;
    for (int i = 0; i < 25000; ++i)
        big += "big " + std::to_string(i) + "\n";
    s.write(r.path, "big.txt", big);
    s.git(r.path, {"add", "."});
    s.git(r.path, {"commit", "-q", "-m", "Base"});
    r.base = s.head(r.path);
    s.write(r.path, "code.cpp", numbered(40, 5, 35));
    s.write(r.path, "ws.txt", "a  b\n");
    s.write(r.path, "blob.bin", std::string("\0\1\2\3\4", 5));
    s.write(r.path, "pic.png", pngHeader(2, 3));
    fs::permissions(r.path / "script.sh", fs::perms::owner_exec, fs::perm_options::add);
    s.git(r.path, {"mv", "old.txt", "new.txt"});
    s.write(r.path, "new.txt", "rename me\nline two\nline three\nline four changed\n");
    std::string big2;
    for (int i = 0; i < 25000; ++i)
        big2 += "BIG " + std::to_string(i) + "\n";
    s.write(r.path, "big.txt", big2);
    s.git(r.path, {"add", "-A"});
    s.git(r.path, {"update-index", "--chmod=+x", "script.sh"}); // the mode change, also where files have none
    s.git(r.path, {"commit", "-q", "-m", "Change everything"});
    r.change = s.head(r.path);
    return r;
}

std::string body(Scenario& s) { return s.child("//Diff", "##diff_body"); }

void showFile(Scenario& s, const std::string& commit, const std::string& path)
{
    s.ctx->ItemClick(("//History/**/###row_" + commit).c_str());
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->changes().rows().empty(); }));
    const std::string ref = s.child("//Changes", "##files") + "/" + Scenario::escapeRef(path) + "/###file_"
        + Scenario::escapeRef(path);
    s.ctx->ItemClick(ref.c_str());
    GG_REQUIRE(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && !d->files.empty() && d->files[0].path() == path;
    }));
    s.showPanel("Diff");
}

const ggui::core::DiffFile* file(Scenario& s)
{
    const auto& d = s.session()->diff().diff();
    return d && !d->files.empty() ? &d->files[0] : nullptr;
}

// A diff read on the test thread, without the UI.
ggui::core::DiffPtr readOne(const fs::path& repo, ggui::core::DiffKind kind, const std::string& path = {},
    const std::string& oldPath = {}, const std::string& commit = {})
{
    using namespace ggui::core;
    const auto handle = gg::git2::openRepository(repo);
    DiffQuery q;
    q.kind = kind;
    q.a = Oid::fromHex(commit);
    q.path = path;
    q.oldPath = oldPath;
    return readDiff(handle.get(), q, gg::CancelToken::none());
}

// The number of milliseconds `fn` needs.
template <class Fn> long long millis(Fn&& fn)
{
    const auto start = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

// True when both files carry the same change.
bool sameChange(const ggui::core::DiffFile& a, const ggui::core::DiffFile& b)
{
    if (a.kind != b.kind || a.oldPath != b.oldPath || a.newPath != b.newPath || a.oldId != b.oldId || a.newId != b.newId
        || a.oldMode != b.oldMode || a.newMode != b.newMode || a.additions != b.additions || a.deletions != b.deletions
        || a.hunks.size() != b.hunks.size())
        return false;
    for (size_t i = 0; i < a.hunks.size(); ++i)
        if (a.hunks[i].header != b.hunks[i].header || a.hunks[i].lines.size() != b.hunks[i].lines.size())
            return false;
    return true;
}

} // namespace

GG_TEST("diff", "unified view, context lines, expandable context")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    const auto* f = file(s);
    GG_REQUIRE(f != nullptr);
    GG_CHECK_EQ(f->hunks.size(), static_cast<size_t>(2));
    GG_CHECK(f->hunks[0].header.rfind("@@ -2,7 +2,7 @@", 0) == 0);
    GG_CHECK_EQ(f->additions, 2);
    GG_CHECK_EQ(f->deletions, 2);
    GG_CHECK(s.itemExists((body(s) + "/###hunk_0").c_str()));
    // The gap before the first hunk reveals only the lines right above it.
    GG_CHECK(s.itemExists((body(s) + "/###expand_down_0").c_str()));
    GG_CHECK(!s.itemExists((body(s) + "/###expand_up_0").c_str()));
    // Context 1: shorter hunks.
    ctx->ItemInputValue("//Diff/Context##diff_context", 1);
    GG_CHECK(s.waitUntil([&] { return file(s) && file(s)->hunks.size() == 2 && file(s)->hunks[0].lines.size() == 4; }));
    ctx->ItemInputValue("//Diff/Context##diff_context", 3);
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->hunks[0].lines.size() == 8; }));
    // The views are rebuilt from the new diff on the next frames: let the rows settle first.
    s.settle();
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((body(s) + "/###expand_up_1").c_str()); }));
    ctx->Yield(2);
    // Gap 1 lies between the two hunks (lines 9-31): each half reveals 10 lines on its side,
    // Shift+click the rest.
    auto shows = [&](int n) { // drawn as "<old> <new> intline<n>=0;" (the helper drops spaces in code)
        const std::string no = std::to_string(n);
        const std::string want = no + " " + no + " intline" + no + "=0;";
        for (const auto& line : s.drawnText(body(s).c_str()))
            if (line == want)
                return true;
        return false;
    };
    GG_CHECK(!shows(9) && !shows(31));
    ctx->ItemClick((body(s) + "/###expand_up_1").c_str());
    GG_CHECK_EQ(s.session()->diff().gapShown(1).top, 10);
    GG_CHECK_EQ(s.session()->diff().gapShown(1).bottom, 0);
    ctx->Yield(2);
    GG_CHECK(shows(9) && shows(18) && !shows(19) && !shows(31));
    ctx->ItemClick((body(s) + "/###expand_down_1").c_str());
    GG_CHECK_EQ(s.session()->diff().gapShown(1).top, 10);
    GG_CHECK_EQ(s.session()->diff().gapShown(1).bottom, 10);
    ctx->Yield(2);
    // Lines 22-31 now sit right above the second hunk (the list runs past the panel's bottom).
    GG_CHECK(shows(22) && !shows(21) && !shows(19));
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->ItemClick((body(s) + "/###expand_down_1").c_str());
    ctx->KeyUp(ImGuiMod_Shift);
    GG_CHECK(s.session()->diff().gapShown(1).all);
    GG_CHECK(!s.itemExists((body(s) + "/###expand_down_1").c_str()));
    GG_CHECK(!s.itemExists((body(s) + "/###expand_up_1").c_str()));
}

GG_TEST("diff", "side-by-side view with syntax highlighting")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    GG_CHECK(s.app.settings().data().diffSideBySide);
    GG_CHECK_STR_EQ(s.session()->diff().languageName(), "C++");
    // Two editors, removed lines left and added lines right, aligned line for line.
    GG_CHECK(s.itemExists(s.child(body(s).c_str(), "##sbs_left").c_str()));
    GG_CHECK(s.itemExists(s.child(body(s).c_str(), "##sbs_right").c_str()));
    // Only code: no hunk rows (the unified view keeps them, with only the function context).
    for (const char* side : {"##sbs_left", "##sbs_right"}) {
        const std::string editor = s.child(body(s).c_str(), side);
        GG_CHECK(!s.itemExists((editor + "/###hunk_0").c_str()));
        const auto lines = s.drawnText(editor.c_str());
        GG_CHECK(lines.size() > 3);
        for (const auto& line : lines)
            GG_CHECK(line.find("@@") == std::string::npos);
    }
    GG_CHECK(s.itemExists((s.child(body(s).c_str(), "##sbs_left") + "/###expand_down_0").c_str()));
    s.comboSelect("//Diff/##diff_view", "Unified");
    ctx->Yield(2);
    GG_CHECK(!s.app.settings().data().diffSideBySide);
}

GG_TEST("diff", "text is selectable with the mouse in both views")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    auto drag = [&](const std::string& windowRef) -> std::string {
        ImGuiWindow* w = ctx->GetWindowByRef(windowRef.c_str());
        GG_CHECK(w != nullptr);
        if (!w) {
            ctx->LogError("no editor window %s", windowRef.c_str());
            return {};
        }
        const float line = ImGui::GetFontSize() + ImGui::GetStyle().ItemSpacing.y;
        // From the middle of the text on the 3rd line to the middle of the 4th line (code lines in both views).
        const ImVec2 from(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.45f, w->InnerRect.Min.y + line * 2.5f);
        const ImVec2 to(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.35f, w->InnerRect.Min.y + line * 3.5f);
        ctx->MouseMoveToPos(from);
        ctx->MouseDown(ImGuiMouseButton_Left);
        ctx->MouseMoveToPos(to);
        ctx->MouseUp(ImGuiMouseButton_Left);
        ctx->Yield(2);
        return s.session()->diff().selectedText();
    };
    // Unified: a free selection across lines (not whole rows) is copied as is.
    const std::string unified = drag(body(s));
    GG_CHECK(unified.find('\n') != std::string::npos);
    GG_CHECK(!unified.empty() && unified.back() != '\n');
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_C);
    GG_CHECK_STR_EQ(s.clipboard(), unified);
    // Side by side: both sides are editors too.
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    const std::string left = drag(s.child(body(s).c_str(), "##sbs_left"));
    GG_CHECK(left.find('\n') != std::string::npos);
    const std::string right = drag(s.child(body(s).c_str(), "##sbs_right"));
    GG_CHECK(right.find('\n') != std::string::npos);
    s.screenshot("diff-side-by-side");
    s.comboSelect("//Diff/##diff_view", "Unified");
    ctx->Yield(2);
    s.screenshot("diff-unified");
}

GG_TEST("diff", "whitespace modes")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "ws.txt");
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK_EQ(file(s)->hunks.size(), static_cast<size_t>(1));
    s.comboSelect("//Diff/##diff_ws", "Whitespace: ignore changes");
    GG_CHECK(s.waitUntil([&] { return !file(s) || file(s)->hunks.empty(); }));
    s.comboSelect("//Diff/##diff_ws", "Whitespace: ignore all");
    GG_CHECK(s.waitUntil([&] { return !file(s) || file(s)->hunks.empty(); }));
    s.comboSelect("//Diff/##diff_ws", "Whitespace: normal");
    GG_CHECK(s.waitUntil([&] { return file(s) && file(s)->hunks.size() == 1; }));
}

GG_TEST("diff", "binary, image, submodule and mode-change placeholders")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "blob.bin");
    GG_CHECK(s.itemText("//Diff/###diff_binary").find("Binary file") != std::string::npos);
    showFile(s, r.change, "pic.png");
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK_STR_EQ(file(s)->oldImage, "1x1");
    GG_CHECK_STR_EQ(file(s)->newImage, "2x3");
    GG_CHECK(s.itemExists("//Diff/###diff_image"));
    showFile(s, r.change, "script.sh");
    GG_CHECK(s.itemText("//Diff/###diff_mode").find("Mode changed 100644") != std::string::npos);

    const fs::path super = s.fixture(Recipe::Submodules);
    GG_REQUIRE(s.openRepository(super));
    showFile(s, s.head(super), "sub");
    GG_CHECK(s.itemText("//Diff/###diff_submodule").find("Submodule sub") != std::string::npos);
    GG_CHECK(file(s) && file(s)->submodule);
    GG_CHECK_STR_EQ(file(s)->newId.hex(), s.revParse(super, "HEAD:sub"));
    // The commit lists of the range, as `git diff --submodule=log`.
    GG_CHECK(s.itemText("//Diff/###diff_submodule_added").find("Commits added") != std::string::npos);
    GG_CHECK(s.itemText("//Diff/###diff_submodule_added_0").find("Sub 3") != std::string::npos);
    GG_CHECK(!s.itemExists("//Diff/###diff_submodule_removed"));
}

GG_TEST("diff", "renames, compare this file with HEAD or the working tree, large diffs")
{
    const DiffRepo r = makeRepo(s);
    s.commitFile(r.path, "code.cpp", numbered(40, 20), "Later change");
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "new.txt");
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK(file(s)->kind == ggui::core::ChangeKind::Renamed);
    GG_CHECK_STR_EQ(file(s)->oldPath, "old.txt");
    // Compare only code.cpp of the "change" commit with HEAD; the control sits on the button row.
    showFile(s, r.change, "code.cpp");
    const ImGuiTestItemInfo view = ctx->ItemInfo("//Diff/##diff_view");
    const ImGuiTestItemInfo vsHead = ctx->ItemInfo("//Diff/##diff_compare_with");
    // In the toolbar (it wraps in a narrow panel): above the diff itself.
    ImGuiWindow* diffBody = ctx->GetWindowByRef(body(s).c_str());
    GG_REQUIRE(diffBody != nullptr);
    GG_CHECK(vsHead.RectFull.Max.y <= diffBody->Pos.y && vsHead.RectFull.Min.y >= view.RectFull.Min.y);
    GG_CHECK((vsHead.ItemFlags & ImGuiItemFlags_Disabled) == 0);
    ctx->ItemInputValue("//Diff/##diff_compare_with", "HEAD");
    GG_CHECK(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && d->query.kind == ggui::core::DiffKind::Commits && d->query.against == "HEAD" && !d->files.empty();
    }));
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK_EQ(file(s)->hunks.size(), static_cast<size_t>(3));
    // The working tree, from the field's menu: HEAD's content plus a local edit.
    s.write(r.path, "code.cpp", s.read(r.path, "code.cpp") + "local\n");
    s.contextMenu("//Diff/##diff_compare_with", "Work Tree");
    GG_CHECK(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && d->query.kind == ggui::core::DiffKind::WorktreeCommit && !d->files.empty();
    }));
    GG_REQUIRE(file(s) != nullptr);
    // "local" is only in the working tree, the old side: a removed line.
    bool localRemoved = false;
    for (const auto& h : file(s)->hunks)
        for (const auto& l : h.lines)
            localRemoved = localRemoved || (l.origin == '-' && l.text == "local");
    GG_CHECK(localRemoved);
    s.contextMenu("//Diff/##diff_compare_with", "Clear");
    GG_CHECK(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && d->query.kind == ggui::core::DiffKind::Commit;
    }));
    // The menu's HEAD: as typed.
    s.contextMenu("//Diff/##diff_compare_with", "HEAD");
    GG_CHECK(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && d->query.kind == ggui::core::DiffKind::Commits && d->query.against == "HEAD" && file(s)
            && file(s)->hunks.size() == 3;
    }));
    s.contextMenu("//Diff/##diff_compare_with", "Clear");
    s.git(r.path, {"checkout", "--", "code.cpp"});
    // Large diff: capped, then loaded in full.
    showFile(s, r.change, "big.txt");
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK(file(s)->truncated);
    ctx->ItemClick("//Diff/Load full diff##load_full");
    GG_CHECK(s.waitUntil([&] { return file(s) && !file(s)->truncated && file(s)->additions == 25000; }, 60.0f));
}

GG_TEST("diff", "select lines, Ctrl+C and the context menu")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    // Rows: 0 = gap, 1-3 = context, 4 = hunk header (above the first change), 5.. = the changes and the rest.
    ctx->ItemClick((body(s) + "/###line_3").c_str());
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->ItemClick((body(s) + "/###line_6").c_str());
    ctx->KeyUp(ImGuiMod_Shift);
    const std::string expected = "int line4 = 0;\nint line5 = 0;\nint line5 = 1; // changed\n";
    GG_CHECK_STR_EQ(s.session()->diff().selectedText(), expected);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_C);
    GG_CHECK_STR_EQ(s.clipboard(), expected);
    ImGui::SetClipboardText("");
    s.contextMenu((body(s) + "/###line_3").c_str(), "Copy");
    GG_CHECK_STR_EQ(s.clipboard(), expected);
    // Right-click outside the selection selects that line first.
    s.contextMenu((body(s) + "/###line_1").c_str(), "Copy");
    GG_CHECK_STR_EQ(s.clipboard(), "int line2 = 0;\n");
    s.contextMenu((body(s) + "/###line_3").c_str(), "Blame file");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "code.cpp" && b->query.commit.hex() == r.change;
    }));
}

GG_TEST("diff", "no @@ ranges in the unified text; copies hold only code")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    const auto* f = file(s);
    GG_REQUIRE(f && f->hunks.size() == 2);
    GG_CHECK(f->hunks[1].header.rfind("@@ ", 0) == 0); // the model keeps the header
    GG_REQUIRE(s.itemExists((body(s) + "/###hunk_1").c_str()));
    // Nothing drawn in the editor is range text; the hunk rows keep their buttons and show only
    // the function context.
    const auto lines = s.drawnText(body(s).c_str());
    GG_CHECK(lines.size() > 3);
    for (const auto& line : lines)
        GG_CHECK(line.find("@@") == std::string::npos);
    GG_CHECK(s.textShown(body(s).c_str(), "int line31 = 0;"));
    // Rows: 0 = gap, 1-9 = hunk 0 (its header is row 4), 10 = the gap between the hunks (collapsed),
    // 11.. = hunk 1 (line 32 is row 11, its header lies above the first change). Select from line 7 (hunk 0) to line 33 (hunk 1).
    ctx->ItemClick((body(s) + "/###line_8").c_str());
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->ItemClick((body(s) + "/###line_12").c_str());
    ctx->KeyUp(ImGuiMod_Shift);
    const std::string expected = "int line7 = 0;\nint line8 = 0;\nint line32 = 0;\nint line33 = 0;\n";
    GG_CHECK_STR_EQ(s.session()->diff().selectedText(), expected);
    ImGui::SetClipboardText("");
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_C);
    GG_CHECK_STR_EQ(s.clipboard(), expected);
    // The clipboard already holds what the editor itself copies (the placeholder and the hunk's
    // function context included): Ctrl+C and Ctrl+Insert still leave only the code.
    const std::string placeholder = "\xe2\x8b\xaf 23 unchanged lines";
    GG_CHECK(s.textShown(body(s).c_str(), placeholder));
    const std::string raw = "int line7 = 0;\nint line8 = 0;\n" + placeholder + "\nint line31 = 0;\nint line32 = 0;\nint line33 = 0;\n";
    for (ImGuiKeyChord copy : {ImGuiKeyChord(ImGuiMod_Ctrl | ImGuiKey_C), ImGuiKeyChord(ImGuiMod_Ctrl | ImGuiKey_Insert)}) {
        ImGui::SetClipboardText(raw.c_str());
        ctx->KeyPress(copy);
        GG_CHECK_STR_EQ(s.clipboard(), expected);
    }
    // Not the editor's copy chords (Ctrl+Shift+C, Ctrl+Shift+Insert, Ctrl+Alt+C): the clipboard stays.
    for (ImGuiKeyChord other : {ImGuiKeyChord(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_C),
             ImGuiKeyChord(ImGuiMod_Ctrl | ImGuiMod_Shift | ImGuiKey_Insert), ImGuiKeyChord(ImGuiMod_Ctrl | ImGuiMod_Alt | ImGuiKey_C)}) {
        ImGui::SetClipboardText("keep");
        ctx->KeyPress(other);
        GG_CHECK_STR_EQ(s.clipboard(), "keep");
    }
    ImGui::SetClipboardText("");
    s.contextMenu((body(s) + "/###line_8").c_str(), "Copy");
    GG_CHECK_STR_EQ(s.clipboard(), expected);
    // A hunk row alone holds no code: nothing is copied over the clipboard.
    ImGui::SetClipboardText("keep");
    GG_REQUIRE(s.itemExists((body(s) + "/###hunkctx_0").c_str()));
    ctx->ItemClick((body(s) + "/###hunkctx_0").c_str());
    GG_CHECK_STR_EQ(s.session()->diff().selectedText(), "");
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_C);
    GG_CHECK_STR_EQ(s.clipboard(), "keep");
}

GG_TEST("diff", "Ctrl+C in the editor's find box copies the find text, not the code selection")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    ctx->ItemClick((body(s) + "/###line_3").c_str());
    GG_CHECK(!s.session()->diff().selectedText().empty());
    ImGui::SetClipboardText("keep");
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_F);
    ctx->Yield(3);
    // Matches nothing, so the code selection stays.
    ctx->KeyCharsAppend("zzz");
    ctx->Yield(2);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_A);
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_C);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.clipboard(), "zzz");
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("diff", "Ctrl+X and Shift+Delete copy the selection and delete nothing, in both views")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    // Selects text in the editor `windowRef` with the mouse (which gives it the keyboard), then cuts it.
    auto cutIn = [&](const std::string& windowRef) {
        ImGuiWindow* w = ctx->GetWindowByRef(windowRef.c_str());
        GG_REQUIRE(w);
        const float line = ImGui::GetFontSize() + ImGui::GetStyle().ItemSpacing.y;
        const ImVec2 from(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.45f, w->InnerRect.Min.y + line * 2.5f);
        const ImVec2 to(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.35f, w->InnerRect.Min.y + line * 3.5f);
        ctx->MouseMoveToPos(from);
        ctx->MouseDown(ImGuiMouseButton_Left);
        ctx->MouseMoveToPos(to);
        ctx->MouseUp(ImGuiMouseButton_Left);
        ctx->Yield(2);
        // What Ctrl+C copies from this editor is what a cut has to copy.
        ImGui::SetClipboardText("");
        ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_C);
        ctx->Yield(2);
        const std::string selected = s.clipboard();
        GG_REQUIRE(selected.find('\n') != std::string::npos);
        GG_CHECK(selected.find("unchanged lines") == std::string::npos && selected.find("\xe2\x8b\xaf") == std::string::npos);
        const auto before = s.drawnText(windowRef.c_str());
        for (ImGuiKeyChord cut : {ImGuiKeyChord(ImGuiMod_Ctrl | ImGuiKey_X), ImGuiKeyChord(ImGuiMod_Shift | ImGuiKey_Delete)}) {
            ImGui::SetClipboardText("");
            ctx->KeyPress(cut);
            ctx->Yield(2);
            GG_CHECK_STR_EQ(s.clipboard(), selected);
            GG_CHECK(s.drawnText(windowRef.c_str()) == before);
        }
    };
    auto waitOutDoubleClick = [&] { ctx->SleepNoSkip(2.0f * ImGui::GetIO().MouseDoubleClickTime, 0.1f); };
    cutIn(body(s));
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    waitOutDoubleClick();
    cutIn(s.child(body(s).c_str(), "##sbs_left"));
    waitOutDoubleClick();
    cutIn(s.child(body(s).c_str(), "##sbs_right"));
}

GG_TEST("diff", "edge cases: GIF, BMP, JPEG and unknown images; CRLF without a final newline; light theme; side-by-side scroll sync; text menu; term views of a conflicted commit")
{
    const DiffRepo r = makeRepo(s);
    auto le = [](std::string& out, unsigned v, int bytes) {
        for (int i = 0; i < bytes; ++i)
            out.push_back(static_cast<char>((v >> (8 * i)) & 0xff));
    };
    std::string gif = "GIF89a";
    le(gif, 3, 2);
    le(gif, 4, 2);
    gif += std::string(8, '\0');
    std::string bmp = "BM" + std::string(16, '\0');
    le(bmp, 5, 4);
    le(bmp, static_cast<unsigned>(-6), 4); // top-down: negative height
    bmp += std::string(8, '\0');
    // JPEG: an APP0 segment, a stray byte, then SOF0 with height 5 and width 7.
    std::string jpg("\xFF\xD8\xFF\xE0\x00\x04\x00\x00\x00\xFF\xC0\x00\x11\x08\x00\x05\x00\x07", 18);
    jpg += std::string(16, '\0');
    s.write(r.path, "a.gif", gif);
    s.write(r.path, "a.bmp", bmp);
    s.write(r.path, "a.jpg", jpg);
    s.write(r.path, "a.webp", std::string("RIFF\0\0\0\0WEBP", 12));
    s.write(r.path, "crlf.txt", "keep\r\nlast\r");
    std::string few;
    for (int i = 0; i < 300; ++i)
        few += "line " + std::to_string(i) + "\n";
    s.write(r.path, "many.txt", few);
    s.git(r.path, {"add", "-A"});
    s.git(r.path, {"commit", "-q", "-m", "Images and CRLF"});
    const std::string images = s.head(r.path);
    s.write(r.path, "crlf.txt", "keep\r\nchanged\r");
    std::string many;
    for (int i = 0; i < 300; ++i)
        many += "changed " + std::to_string(i) + "\n";
    s.write(r.path, "many.txt", many);
    s.git(r.path, {"add", "-A"});
    s.git(r.path, {"commit", "-q", "-m", "CRLF change"});
    const std::string crlf = s.head(r.path);
    GG_REQUIRE(s.openRepository(r.path));

    const std::pair<const char*, const char*> dims[] = {{"a.gif", "3x4"}, {"a.bmp", "5x6"}, {"a.jpg", "7x5"}, {"a.webp", ""}};
    for (const auto& [path, expected] : dims) {
        showFile(s, images, path);
        GG_REQUIRE(file(s) != nullptr);
        GG_CHECK_STR_EQ(file(s)->newImage, expected);
        GG_CHECK(s.textShown("//Diff", std::string("(none) <icon> ") /* the arrow is an icon glyph, drawn text shows it as <icon> */ + (*expected ? expected : "?")));
    }

    // The last line ends with a lone CR and no newline: shown without the CR, marked "\".
    showFile(s, crlf, "crlf.txt");
    GG_REQUIRE(file(s) != nullptr && !file(s)->hunks.empty());
    const auto& lines = file(s)->hunks[0].lines;
    GG_CHECK(std::any_of(lines.begin(), lines.end(), [](const auto& l) { return l.noNewline && l.origin == '+'; }));
    ctx->MouseMove((body(s) + "/###line_2").c_str()); // no hunk row: this hunk has no function context
    ctx->Yield(2);
    GG_CHECK(!s.textShown(body(s).c_str(), "changed\r"));

    // Light theme: the editors take the light palette.
    s.app.openSettings();
    ctx->Yield(2);
    s.comboSelect("//Settings/##settings_tabs/General/Theme##theme", "Light");
    ctx->Yield(3);
    showFile(s, r.change, "code.cpp");
    GG_CHECK(s.textShown(body(s).c_str(), "int line5 = 1; // changed"));
    s.comboSelect("//Settings/##settings_tabs/General/Theme##theme", "Dark");
    ctx->WindowClose("//Settings");
    ctx->Yield(2);

    // A right-click in the text (not the gutter) selects that line and opens the same menu.
    {
        ImGuiWindow* w = ctx->GetWindowByRef(body(s).c_str());
        GG_REQUIRE(w != nullptr);
        const float line = ImGui::GetFontSize() + ImGui::GetStyle().ItemSpacing.y;
        ctx->MouseMoveToPos(ImVec2(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.5f, w->InnerRect.Min.y + line * 3.5f));
        ctx->MouseClick(ImGuiMouseButton_Right);
        ctx->Yield(3);
        GG_CHECK(!s.session()->diff().selectedText().empty());
        ctx->KeyPress(ImGuiKey_Escape);
        ctx->Yield(2);
    }

    // Side by side: scrolling either editor scrolls the other.
    showFile(s, crlf, "many.txt");
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    ImGuiWindow* left = ctx->GetWindowByRef(s.child(body(s).c_str(), "##sbs_left").c_str());
    ImGuiWindow* right = ctx->GetWindowByRef(s.child(body(s).c_str(), "##sbs_right").c_str());
    GG_REQUIRE(left && right);
    ctx->MouseMoveToPos(left->InnerRect.GetCenter());
    ctx->MouseWheelY(-10.0f);
    ctx->Yield(4);
    GG_CHECK(left->Scroll.y > 0.0f);
    GG_CHECK_EQ(right->Scroll.y, left->Scroll.y);
    ctx->MouseMoveToPos(right->InnerRect.GetCenter());
    ctx->MouseWheelY(-10.0f);
    ctx->Yield(4);
    GG_CHECK(right->Scroll.y > 0.0f);
    GG_CHECK_EQ(left->Scroll.y, right->Scroll.y);
    s.comboSelect("//Diff/##diff_view", "Unified");

    // A committed first-class conflict: its file in the commit offers the term views too.
    const fs::path conflicted = s.fixture(Recipe::Conflicted2);
    GG_REQUIRE(s.openRepository(conflicted));
    const std::string commit = s.revParse(conflicted, "HEAD~1");
    GG_REQUIRE(s.waitUntil([&] { return s.session()->conflictsOf(ggui::core::Oid::fromHex(commit)) != nullptr; }));
    showFile(s, commit, "conflict.txt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Diff/##term_view"); }));
    s.comboSelect("//Diff/##term_view", "Base " ICON_MS_ARROW_RIGHT_ALT " side 1");
    GG_CHECK(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && d->query.kind == ggui::core::DiffKind::Term && d->query.a.hex() == commit;
    }));
    // HEAD keeps the conflict, so the working tree file has it too: its term views read the file.
    ctx->ItemClick("//History/**/###row_wt");
    const std::string wt = s.child("//Changes", "##files") + "/Conflicted/conflict.txt/###file_conflict.txt";
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(wt.c_str()); }));
    ctx->ItemClick(wt.c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Diff/##term_view"); }));
    s.comboSelect("//Diff/##term_view", "Base " ICON_MS_ARROW_RIGHT_ALT " side 2");
    GG_CHECK(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && d->query.kind == ggui::core::DiffKind::Term && d->query.a.isNull() && d->query.stageB == 1;
    }));
}

GG_TEST("diff", "more edges: a copied file (and blame before it), files over the text limit, an untracked image, blame of an untracked file")
{
    const fs::path repo = s.fixture(Recipe::Empty, "more-edges");
    std::string original;
    for (int i = 0; i < 30; ++i)
        original += "original line " + std::to_string(i) + "\n";
    // Lines of about 1 MB each: 3 MB of text in 3 lines.
    const std::string mb(1024 * 1024, 'x');
    s.write(repo, "source.txt", original);
    s.write(repo, "huge.txt", mb + "1\n" + mb + "2\n" + mb + "3\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "base"});
    // A copy of source.txt (and a small change to it) is detected as a copy.
    s.write(repo, "copy.txt", original);
    s.write(repo, "source.txt", original + "one more\n");
    s.write(repo, "huge.txt", mb + "1\n" + mb + "two\n" + mb + "3\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "copy and grow"});
    const std::string commit = s.head(repo);
    s.write(repo, "huge.txt", mb + "one\n" + mb + "two\n" + mb + "3\n");
    s.write(repo, "new.png", pngHeader(4, 5));
    s.write(repo, "scratch.txt", "not committed\n");
    GG_REQUIRE(s.openRepository(repo));

    showFile(s, commit, "copy.txt");
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK(file(s)->kind == ggui::core::ChangeKind::Copied);
    GG_CHECK_STR_EQ(file(s)->oldPath, "source.txt");
    // Blame before the copy: source.txt in the parent.
    s.contextMenu((s.child("//Changes", "##files") + "/copy.txt/###file_copy.txt").c_str(), "Blame file");
    s.showPanel("Blame");
    GG_REQUIRE(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "copy.txt" && !b->lines.empty();
    }));
    // The panel may not draw its lines for some frames after the blame arrives.
    std::string blameLine;
    GG_REQUIRE(s.waitUntil([&] {
        const std::string editor = s.child("//Blame", "##blame_editor");
        if (ctx->GetWindowByRef(editor.c_str()))
            ctx->ScrollToTop(editor.c_str()); // line 1 is drawn only while the view is at the top
        blameLine = editor + "/###blame_line_1";
        return s.itemExists(blameLine.c_str());
    }));
    s.contextMenu(blameLine.c_str(), "Blame before this change");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "source.txt";
    }));
    // Over the text limit: the hunks are there, the full texts (for more context) are not.
    showFile(s, commit, "huge.txt");
    GG_REQUIRE(file(s) != nullptr);
    GG_CHECK(!file(s)->hunks.empty());
    GG_CHECK(!file(s)->oldText);
    GG_CHECK(!file(s)->newText);
    ctx->ItemClick("//History/**/###row_wt");
    const std::string unstaged = s.child("//Changes", "##files") + "/Unstaged/huge.txt/###file_huge.txt";
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(unstaged.c_str()); }));
    ctx->ItemClick(unstaged.c_str());
    GG_REQUIRE(s.waitUntil([&] {
        const auto& d = s.session()->diff().diff();
        return d && !d->files.empty() && d->files[0].path() == "huge.txt";
    }));
    GG_CHECK(!file(s)->newText);
    // An untracked image: its size read from the working tree.
    const std::string png = s.child("//Changes", "##files") + "/Untracked/new.png/###file_new.png";
    ctx->ItemClick(png.c_str());
    GG_CHECK(s.waitUntil([&] { return file(s) && file(s)->path() == "new.png" && file(s)->newImage == "4x5"; }));
    // Blame of a very long file stops after its first 50,000 lines.
    std::string many;
    for (int i = 0; i < 50010; ++i)
        many += std::to_string(i) + "\n";
    s.write(repo, "many.txt", many);
    s.git(repo, {"add", "many.txt"});
    s.git(repo, {"commit", "-q", "-m", "many lines"});
    const std::string manyCommit = s.head(repo);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(("//History/**/###row_" + manyCommit).c_str()); }));
    s.settle(); // the history reload ends before the click, so the click selects this commit
    ctx->ItemClick(("//History/**/###row_" + manyCommit).c_str());
    const std::string manyRow = s.child("//Changes", "##files") + "/many.txt/###file_many.txt";
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(manyRow.c_str()); }));
    s.contextMenu(manyRow.c_str(), "Blame file");
    s.showPanel("Blame");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "many.txt" && b->truncated && b->lines.size() == 50000;
    }, 60.0f));
    ctx->ItemClick("//History/**/###row_wt");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((s.child("//Changes", "##files") + "/Untracked/scratch.txt/###file_scratch.txt").c_str()); }));
    // Blame of a file git does not know yet: every line is uncommitted.
    s.contextMenu((s.child("//Changes", "##files") + "/Untracked/scratch.txt/###file_scratch.txt").c_str(), "Blame file");
    s.showPanel("Blame");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "scratch.txt" && b->lines.size() == 1 && b->lines[0].author == "Not committed yet";
    }));
}

GG_TEST("diff", "side by side across files: switching, a binary file, Shift+click first, blame from the working tree; an added submodule")
{
    const DiffRepo r = makeRepo(s);
    s.write(r.path, "code.cpp", numbered(40, 12));
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    // Another file while side by side: both editors start at the top; a binary file has no editors.
    showFile(s, r.change, "new.txt");
    GG_CHECK(s.itemExists(s.child(body(s).c_str(), "##sbs_left").c_str()));
    showFile(s, r.change, "blob.bin");
    GG_CHECK(s.itemText("//Diff/###diff_binary").find("Binary file") != std::string::npos);
    GG_CHECK(!s.itemExists(body(s).c_str()));
    s.comboSelect("//Diff/##diff_view", "Unified");
    // Shift+click with nothing selected yet selects from that line.
    showFile(s, r.change, "code.cpp");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((body(s) + "/###line_3").c_str()); }));
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->ItemClick((body(s) + "/###line_3").c_str());
    ctx->KeyUp(ImGuiMod_Shift);
    GG_CHECK(!s.session()->diff().selectedText().empty());
    // Blame from a working tree file's diff: the working tree version.
    ctx->ItemClick("//History/**/###row_wt");
    const std::string wtFile = s.child("//Changes", "##files") + "/Unstaged/code.cpp/###file_code.cpp";
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(wtFile.c_str()); }));
    ctx->ItemClick(wtFile.c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((body(s) + "/###line_1").c_str()); }));
    s.contextMenu((body(s) + "/###line_1").c_str(), "Blame file");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "code.cpp" && b->query.commit.isNull();
    }));
    // The commit that added a submodule: no old side, and no commit lists.
    const fs::path super = s.fixture(Recipe::Submodules);
    GG_REQUIRE(s.openRepository(super));
    showFile(s, s.revParse(super, "HEAD~1"), "sub");
    GG_CHECK(s.itemExists("//Diff/###diff_submodule"));
    GG_CHECK(file(s) && file(s)->submoduleDiff.oldId.isNull() && !file(s)->submoduleDiff.newId.isNull());
    GG_CHECK(!s.itemExists("//Diff/###diff_submodule_added"));
}

GG_TEST("diff", "Shift+click after the diff shrinks selects from the clicked line")
{
    const DiffRepo r = makeRepo(s);
    GG_REQUIRE(s.openRepository(r.path));
    showFile(s, r.change, "code.cpp");
    s.settle();
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((body(s) + "/###line_15").c_str()); }));
    ctx->ItemClick((body(s) + "/###line_15").c_str()); // the anchor lies near the end
    ctx->ItemInputValue("//Diff/Context##diff_context", 0);
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->hunks.size() == 2 && file(s)->hunks[0].lines.size() == 2; }));
    s.settle();
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists((body(s) + "/###line_2").c_str()); }));
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->ItemClick((body(s) + "/###line_2").c_str());
    ctx->KeyUp(ImGuiMod_Shift);
    GG_CHECK(!s.session()->diff().selectedText().empty());
}

GG_TEST("diff", "hunk navigation: buttons and Alt+Down / Alt+Up scroll to the next and previous hunk in both views")
{
    const fs::path repo = s.fixture(Recipe::Empty, "hunknav");
    s.write(repo, "nav.cpp", numbered(400));
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Base"});
    std::string changed;
    for (int i = 1; i <= 400; ++i)
        changed += (i % 80 == 40) ? "int line" + std::to_string(i) + " = 1; // changed\n" : "int line" + std::to_string(i) + " = 0;\n";
    s.write(repo, "nav.cpp", changed); // 5 hunks: lines 40, 120, 200, 280, 360
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Change"});
    GG_REQUIRE(s.openRepository(repo));
    showFile(s, s.head(repo), "nav.cpp");
    GG_REQUIRE(file(s) != nullptr);
    GG_REQUIRE(file(s)->hunks.size() == 5);
    auto& diff = s.session()->diff();
    ctx->ItemInputValue("//Diff/Context##diff_context", 12);
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->hunks.size() == 5 && file(s)->hunks[0].lines.size() == 26; }));
    ctx->WindowFocus("//Diff");
    auto key = [&](ImGuiKeyChord chord) {
        ctx->KeyPress(chord);
        ctx->Yield(3);
    };
    for (bool sideBySide : {false, true}) {
        s.comboSelect("//Diff/##diff_view", sideBySide ? "Side by side" : "Unified");
        s.settle();
        GG_REQUIRE(s.waitUntil([&] { return diff.hunkLine(4) > 0; }));
        ctx->Yield(3);
        for (int i = 0; i < 6; ++i) // back before the first hunk, wherever the view was left
            key(ImGuiMod_Alt | ImGuiKey_UpArrow);
        // Every hunk lies below the previous one, so the top line follows them one by one.
        auto atTop = [&](int h) { return diff.topLine() >= diff.hunkLine(h) - 1 && diff.topLine() <= diff.hunkLine(h); };
        if (diff.topLine() < diff.hunkLine(0)) { // the unified view starts above the first hunk's header
            ctx->ItemClick("//Diff/##diff_next_hunk");
            ctx->Yield(3);
        }
        GG_CHECK_EQ(diff.topLine(), diff.hunkLine(0));
        ctx->ItemClick("//Diff/##diff_next_hunk");
        ctx->Yield(3);
        GG_CHECK(atTop(1));
        key(ImGuiMod_Alt | ImGuiKey_DownArrow);
        GG_CHECK(atTop(2));
        {
            // The key is the panel's: ImGui neither toggled its menu layer nor lost the Diff window.
            ImGuiContext& g = *ImGui::GetCurrentContext();
            GG_CHECK(g.NavLayer == ImGuiNavLayer_Main);
            GG_CHECK(g.NavWindow && g.NavWindow->RootWindow->Name == std::string("Diff"));
        }
        key(ImGuiMod_Alt | ImGuiKey_UpArrow);
        GG_CHECK(atTop(1));
        ctx->ItemClick("//Diff/##diff_prev_hunk");
        ctx->Yield(3);
        GG_CHECK(atTop(0));
        // Past the last hunk nothing moves (the last hunks may not reach the top: the view ends);
        // back at the first, Previous stops too.
        for (int i = 0; i < 4; ++i)
            key(ImGuiMod_Alt | ImGuiKey_DownArrow);
        GG_CHECK(diff.topLine() >= diff.hunkLine(3));
        const int last = diff.topLine();
        key(ImGuiMod_Alt | ImGuiKey_DownArrow);
        GG_CHECK_EQ(diff.topLine(), last);
        GG_CHECK(diff.hunkTarget(true) < 0);
        for (int i = 0; i < 5; ++i)
            key(ImGuiMod_Alt | ImGuiKey_UpArrow);
        GG_CHECK(diff.hunkTarget(false) < 0);
        GG_CHECK(atTop(0));
        // Alt held across two presses: the chord keeps working (a hotkey must not make Alt read as released).
        ctx->KeyDown(ImGuiMod_Alt);
        ctx->KeyPress(ImGuiKey_DownArrow);
        ctx->Yield(3);
        GG_CHECK(atTop(1));
        ctx->KeyPress(ImGuiKey_DownArrow);
        ctx->Yield(3);
        GG_CHECK(atTop(2));
        ctx->KeyUp(ImGuiMod_Alt);
        ctx->Yield(3);
        GG_CHECK(ImGui::GetCurrentContext()->NavLayer == ImGuiNavLayer_Main);
        key(ImGuiMod_Alt | ImGuiKey_UpArrow);
        key(ImGuiMod_Alt | ImGuiKey_UpArrow);
        GG_CHECK(atTop(0));
    }
    s.comboSelect("//Diff/##diff_view", "Unified");
}

GG_TEST("diff", "a single-file query equals the whole-tree query for that file")
{
    using ggui::core::ChangeKind;
    using ggui::core::DiffKind;
    const fs::path repo = s.fixture(Recipe::Empty, "single-file");
    // Windows cannot create a file name with '*' or '?'. A bracket name is the glob trap there.
#ifdef _WIN32
    const std::string funny = "x [y]z.txt";
#else
    const std::string funny = "x *y?.txt";
#endif
    for (const char* name : {"mod.txt", "sub/dir/deep.txt", "del.txt", "stage.txt", "a[1].txt", "a1.txt", "x yz.txt"})
        s.write(repo, name, tagged(name, 12));
    s.write(repo, funny, tagged(funny, 12));
    s.write(repo, "ren_old.txt", "rename me\nline two\nline three\nline four\n");
    s.write(repo, "wd_old.txt", "move me\nline two\nline three\nline four\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Base"});
    s.git(repo, {"mv", "ren_old.txt", "ren_new.txt"});
    s.write(repo, "ren_new.txt", "rename me\nline two\nline three\nline four changed\n");
    s.git(repo, {"commit", "-q", "-a", "-m", "Rename"});
    const std::string renameCommit = s.head(repo);
    s.git(repo, {"mv", "ren_new.txt", "ren_again.txt"});
    s.write(repo, "stage.txt", tagged("stage.txt", 12, 3));
    s.git(repo, {"add", "-A"}); // staged: a rename and a modification
    for (const char* name : {"mod.txt", "sub/dir/deep.txt", "a[1].txt", "a1.txt", "x yz.txt"})
        s.write(repo, name, tagged(name, 12, 2, 9));
    s.write(repo, funny, tagged(funny, 12, 4));
    fs::remove(repo / "del.txt");
    s.write(repo, "new.txt", tagged("new.txt", 5));
    s.write(repo, "u [1].txt", tagged("u [1].txt", 5));
    fs::rename(repo / "wd_old.txt", repo / "wd_new.txt"); // a rename in the working tree only
    s.write(repo, "wd_new.txt", "move me\nline two\nline three\nline four changed\n");

    struct Case {
        DiffKind kind;
        std::string path, oldPath, commit;
        ChangeKind expected;
    };
    const std::vector<Case> cases = {
        {DiffKind::Unstaged, "mod.txt", "", "", ChangeKind::Modified},
        {DiffKind::Unstaged, "sub/dir/deep.txt", "", "", ChangeKind::Modified},
        {DiffKind::Unstaged, "del.txt", "", "", ChangeKind::Deleted},
        {DiffKind::Unstaged, "new.txt", "", "", ChangeKind::Untracked},
        {DiffKind::Unstaged, "u [1].txt", "", "", ChangeKind::Untracked},
        {DiffKind::Unstaged, "a[1].txt", "", "", ChangeKind::Modified},
        {DiffKind::Unstaged, "a1.txt", "", "", ChangeKind::Modified},
        {DiffKind::Unstaged, funny, "", "", ChangeKind::Modified},
        {DiffKind::Unstaged, "x yz.txt", "", "", ChangeKind::Modified},
        {DiffKind::Unstaged, "wd_new.txt", "wd_old.txt", "", ChangeKind::Renamed},
        {DiffKind::Staged, "stage.txt", "", "", ChangeKind::Modified},
        {DiffKind::Staged, "ren_again.txt", "ren_new.txt", "", ChangeKind::Renamed},
        {DiffKind::Commit, "ren_new.txt", "ren_old.txt", renameCommit, ChangeKind::Renamed},
    };
    const auto whole = [&](DiffKind kind, const std::string& commit) { return readOne(repo, kind, "", "", commit); };
    for (const auto& c : cases) {
        const auto one = readOne(repo, c.kind, c.path, c.oldPath, c.commit);
        const auto all = whole(c.kind, c.commit);
        GG_REQUIRE(one && all);
        GG_CHECK_STR_EQ(one->error, "");
        std::vector<const ggui::core::DiffFile*> expected;
        for (const auto& f : all->files)
            if (f.newPath == c.path || f.oldPath == c.path)
                expected.push_back(&f);
        GG_CHECK_EQ(one->files.size(), static_cast<size_t>(1));
        GG_CHECK_EQ(expected.size(), static_cast<size_t>(1));
        if (one->files.size() != 1 || expected.size() != 1)
            continue;
        GG_CHECK(sameChange(one->files[0], *expected[0]));
        GG_CHECK(one->files[0].kind == c.expected);
        GG_CHECK_STR_EQ(one->files[0].path(), c.path);
    }
    // Without the old path the rename source is out of the diff: the new file is a plain addition.
    const auto noOld = readOne(repo, DiffKind::Staged, "ren_again.txt");
    GG_REQUIRE(noOld->files.size() == 1);
    GG_CHECK(noOld->files[0].kind == ChangeKind::Added);
    // Several exact paths, with a name that a glob would also match.
    {
        const auto handle = gg::git2::openRepository(repo);
        ggui::core::DiffQuery q;
        q.kind = DiffKind::Unstaged;
        q.paths = {"a[1].txt", funny};
        const auto d = readDiff(handle.get(), q, gg::CancelToken::none());
        GG_CHECK_EQ(d->files.size(), static_cast<size_t>(2));
    }
}

GG_TEST("diff", "a single-file query does not scan the working tree")
{
    using ggui::core::DiffKind;
    const fs::path repo = s.fixture(Recipe::Empty, "single-file-scan");
    s.write(repo, "tracked.txt", numbered(10));
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Base"});
    s.write(repo, "tracked.txt", numbered(10, 4));
    for (int i = 0; i < 5000; ++i)
        s.write(repo, "untracked/d" + std::to_string(i % 50) + "/file" + std::to_string(i) + ".txt",
            "untracked file " + std::to_string(i) + "\nsecond line\nthird line\n");
    s.write(repo, "untracked/d7/target.txt", "the file in question\n");
    ggui::core::DiffPtr tracked, untracked, everything;
    const long long trackedMs = millis([&] { tracked = readOne(repo, DiffKind::Unstaged, "tracked.txt"); });
    const long long untrackedMs = millis([&] { untracked = readOne(repo, DiffKind::Unstaged, "untracked/d7/target.txt"); });
    const long long wholeMs = millis([&] { everything = readOne(repo, DiffKind::Unstaged); });
    spdlog::info("single-file diff, 5000 untracked files: tracked {} ms, untracked {} ms; whole tree {} ms", trackedMs,
        untrackedMs, wholeMs);
    GG_CHECK_EQ(tracked->files.size(), static_cast<size_t>(1));
    GG_CHECK_EQ(untracked->files.size(), static_cast<size_t>(1));
    GG_CHECK_EQ(everything->files.size(), static_cast<size_t>(5002));
    GG_CHECK(trackedMs < 2000 && untrackedMs < 2000);
    GG_CHECK(trackedMs < wholeMs / 4 && untrackedMs < wholeMs / 4); // before the change: about the same as the whole tree

    // libgit2 reports each pair of entries that it compares. A literal pathspec keeps the count small.
    auto visited = [&](bool limited) {
        const auto handle = gg::git2::openRepository(repo);
        git_index* index = nullptr;
        git_repository_index(&index, handle.get());
        git_diff_options opts = GIT_DIFF_OPTIONS_INIT;
        opts.flags = GIT_DIFF_INCLUDE_UNTRACKED | GIT_DIFF_RECURSE_UNTRACKED_DIRS;
        char path[] = "tracked.txt";
        char* paths[] = {path};
        if (limited) {
            opts.pathspec.strings = paths;
            opts.pathspec.count = 1;
            opts.flags |= GIT_DIFF_DISABLE_PATHSPEC_MATCH;
        }
        int count = 0;
        opts.payload = &count;
        opts.progress_cb = [](const git_diff*, const char*, const char*, void* payload) {
            ++*static_cast<int*>(payload);
            return 0;
        };
        git_diff* diff = nullptr;
        git_diff_index_to_workdir(&diff, handle.get(), index, &opts);
        git_diff_free(diff);
        git_index_free(index);
        return count;
    };
    const int all = visited(false), one = visited(true);
    spdlog::info("entries visited: whole tree {}, one literal path {}", all, one);
    GG_CHECK(all >= 5000);
    GG_CHECK(one <= 5);
}

GG_TEST("diff", "a single-file query on the large repository is quick")
{
    using ggui::core::DiffKind;
    const fs::path big = s.largeFixture();
    const fs::path repo = s.path("big-diff-clone");
    s.git(s.root(), {"clone", "-q", "--shared", "--no-checkout", big.string(), repo.string()});
    s.git(repo, {"checkout", "-q", "main"});
    s.write(repo, "dir000/file00000.txt", "modified\n");
    s.write(repo, "dir000/new-file.txt", "new\n");
    ggui::core::DiffPtr one, added, whole;
    // The first query reads the index and warms the file cache.
    readOne(repo, DiffKind::Unstaged, "dir000/file00000.txt");
    // The best of three: one pause of a shared CI runner is longer than the time to measure.
    const auto best = [](auto&& fn) { return std::min({millis(fn), millis(fn), millis(fn)}); };
    const long long modifiedMs = best([&] { one = readOne(repo, DiffKind::Unstaged, "dir000/file00000.txt"); });
    const long long addedMs = best([&] { added = readOne(repo, DiffKind::Unstaged, "dir000/new-file.txt"); });
    const long long wholeMs = best([&] { whole = readOne(repo, DiffKind::Unstaged); });
    spdlog::info("large repository, single-file diff: modified {} ms, untracked {} ms; whole tree {} ms", modifiedMs,
        addedMs, wholeMs);
    GG_CHECK_EQ(one->files.size(), static_cast<size_t>(1));
    GG_CHECK_EQ(added->files.size(), static_cast<size_t>(1));
    GG_CHECK_EQ(whole->files.size(), static_cast<size_t>(2));
    GG_CHECK(modifiedMs < 2000);
    GG_CHECK(addedMs < 2000);
    GG_CHECK(modifiedMs < wholeMs / 2 && addedMs < wholeMs / 2);
}

GG_TEST("diff", "eol: a CRLF working file with an LF blob (core.autocrlf) shows only the real changes")
{
    const fs::path repo = s.fixture(Recipe::Empty, "eol-diff");
    s.useAutocrlf(repo);
    s.commitFile(repo, "f.txt", "one\ntwo\nthree\nfour\n", "Add f");
    GG_CHECK_STR_EQ(s.git(repo, {"show", "HEAD:f.txt"}).out, "one\ntwo\nthree\nfour\n");
    s.writeCrlf(repo, "f.txt", "one\nTWO\nthree\nfour\n");
    const auto d = readOne(repo, ggui::core::DiffKind::Unstaged, "f.txt");
    GG_REQUIRE(d && d->files.size() == 1);
    GG_CHECK_EQ(d->files[0].additions, 1);
    GG_CHECK_EQ(d->files[0].deletions, 1);
    // The text for context expansion has no CR.
    GG_REQUIRE(d->files[0].newText && d->files[0].newText->size() == 4);
    GG_CHECK_STR_EQ((*d->files[0].newText)[1], "TWO");
}

GG_TEST("diff", "many files share one line budget: the later files are truncated, the earlier ones are whole")
{
    const fs::path repo = s.fixture(Recipe::Empty, "budget-diff");
    s.commitFile(repo, "base.txt", "base\n", "Add base");
    // Each file is under the per-file cap; together they are over the total budget.
    constexpr int kFiles = 12;
    std::string text;
    for (int i = 0; i < 19000; ++i)
        text += "line " + std::to_string(i) + "\n";
    for (int i = 0; i < kFiles; ++i)
        s.write(repo, "f" + std::string(i < 10 ? "0" : "") + std::to_string(i) + ".txt", text);
    const auto d = readOne(repo, ggui::core::DiffKind::Unstaged);
    GG_REQUIRE(d && d->files.size() == static_cast<size_t>(kFiles));
    GG_CHECK(!d->files[0].truncated);
    GG_CHECK_EQ(d->files[0].additions, 19000);
    GG_CHECK(!d->files[9].truncated);
    GG_CHECK(d->files[kFiles - 1].truncated);
}

namespace {

// A long file with five hunks and a short second file, both changed in the last commit.
fs::path makeKeepRepo(Scenario& s)
{
    const fs::path repo = s.fixture(Recipe::Empty, "keepstate");
    s.write(repo, "nav.cpp", numbered(400));
    s.write(repo, "small.txt", "one\ntwo\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Base"});
    std::string changed;
    for (int i = 1; i <= 400; ++i)
        changed += (i % 80 == 40) ? "int line" + std::to_string(i) + " = 1; // changed\n" : "int line" + std::to_string(i) + " = 0;\n";
    s.write(repo, "nav.cpp", changed);
    s.write(repo, "small.txt", "one\nTWO\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Change"});
    return repo;
}

} // namespace

GG_TEST("diff", "a refresh with the same content keeps the scroll and the selection")
{
    const fs::path repo = makeKeepRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    showFile(s, s.head(repo), "nav.cpp");
    auto& diff = s.session()->diff();
    ctx->WindowFocus("//Diff");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->Yield(3);
    const int top = diff.topLine();
    GG_REQUIRE(top > 0);
    ImGuiWindow* w = ctx->GetWindowByRef(body(s).c_str());
    GG_REQUIRE(w != nullptr);
    const float line = ImGui::GetFontSize() + ImGui::GetStyle().ItemSpacing.y;
    ctx->MouseMoveToPos(ImVec2(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.45f, w->InnerRect.Min.y + line * 2.5f));
    ctx->MouseDown(ImGuiMouseButton_Left);
    ctx->MouseMoveToPos(ImVec2(w->InnerRect.Min.x + w->InnerRect.GetWidth() * 0.35f, w->InnerRect.Min.y + line * 3.5f));
    ctx->MouseUp(ImGuiMouseButton_Left);
    ctx->Yield(2);
    const std::string selected = diff.selectedText();
    GG_REQUIRE(!selected.empty());
    const auto before = diff.diff();
    diff.refreshIfShowing();
    GG_REQUIRE(s.waitUntil([&] { return diff.diff() && diff.diff() != before; }));
    ctx->Yield(3);
    GG_CHECK_EQ(diff.topLine(), top);
    GG_CHECK_STR_EQ(diff.selectedText(), selected);
}

GG_TEST("diff", "a switch from unified to side by side shows the split text of a diff loaded in unified")
{
    const fs::path repo = makeKeepRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    showFile(s, s.head(repo), "small.txt");
    GG_CHECK(!s.app.settings().data().diffSideBySide);
    s.comboSelect("//Diff/##diff_view", "Side by side");
    ctx->Yield(3);
    const auto left = s.drawnText(s.child(body(s).c_str(), "##sbs_left").c_str());
    const auto right = s.drawnText(s.child(body(s).c_str(), "##sbs_right").c_str());
    auto has = [](const std::vector<std::string>& v, const char* text) {
        return std::any_of(v.begin(), v.end(), [&](const std::string& l) { return l.find(text) != std::string::npos; });
    };
    GG_CHECK(has(left, "two") && !has(left, "TWO"));
    GG_CHECK(has(right, "TWO") && !has(right, "two"));
    s.comboSelect("//Diff/##diff_view", "Unified");
    ctx->Yield(2);
}

GG_TEST("diff", "a different file still resets the scroll")
{
    const fs::path repo = makeKeepRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    showFile(s, s.head(repo), "nav.cpp");
    auto& diff = s.session()->diff();
    ctx->WindowFocus("//Diff");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->Yield(3);
    GG_REQUIRE(diff.topLine() > 0);
    const std::string ref = s.child("//Changes", "##files") + "/" + Scenario::escapeRef("small.txt") + "/###file_"
        + Scenario::escapeRef("small.txt");
    ctx->ItemClick(ref.c_str());
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->path() == "small.txt"; }));
    ctx->Yield(3);
    GG_CHECK_EQ(diff.topLine(), 0);
    showFile(s, s.head(repo), "nav.cpp");
    ctx->Yield(3);
    GG_CHECK_EQ(diff.topLine(), 0);
}

GG_TEST("diff", "the same path in another group of the working tree resets the scroll")
{
    const fs::path repo = makeKeepRepo(s);
    auto edit = [&](int value) {
        std::string text;
        for (int i = 1; i <= 400; ++i)
            text += "int line" + std::to_string(i) + " = " + (i % 80 == 40 ? std::to_string(value) : "0") + ";\n";
        s.write(repo, "nav.cpp", text);
    };
    edit(2);
    s.git(repo, {"add", "nav.cpp"});
    edit(3);
    GG_REQUIRE(s.openRepository(repo));
    ctx->ItemClick("//History/**/###row_wt");
    auto fileRef = [&](const char* group) {
        return s.child("//Changes", "##files") + "/" + group + "/nav.cpp/###file_nav.cpp";
    };
    auto& diff = s.session()->diff();
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(fileRef("Unstaged").c_str()) && s.itemExists(fileRef("Staged").c_str()); }));
    ctx->ItemClick(fileRef("Unstaged").c_str());
    s.showPanel("Diff");
    ctx->WindowFocus("//Diff");
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->hunks.size() == 5; }));
    ctx->Yield(3);
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->Yield(3);
    GG_REQUIRE(diff.topLine() > 0);
    const auto before = diff.diff();
    ctx->ItemClick(fileRef("Staged").c_str());
    GG_REQUIRE(s.waitUntil([&] { return diff.diff() && diff.diff() != before; }));
    ctx->Yield(3);
    GG_CHECK_EQ(diff.topLine(), 0);
}

GG_TEST("diff", "image size of a large image reads only a prefix")
{
    using namespace ggui::core;
    const DiffRepo r = makeRepo(s);
    std::string png("\x89PNG\r\n\x1a\n\0\0\0\rIHDR\0\0\0\x07\0\0\0\x09", 24);
    png.append(6 * 1024 * 1024, 'x'); // pixel data: the parser never needs it
    s.write(r.path, "big.png", png);
    s.git(r.path, {"add", "big.png"});
    s.git(r.path, {"commit", "-q", "-m", "Big image"});
    const std::string head = s.head(r.path);
    const std::uint64_t before = gImageBytesRead;
    auto d = readOne(r.path, DiffKind::Commit, "big.png", {}, head);
    GG_REQUIRE(d && !d->files.empty());
    GG_CHECK_STR_EQ(d->files[0].newImage, "7x9");
    GG_CHECK(gImageBytesRead - before <= 1024 * 1024);
    s.write(r.path, "big.png", png + "more");
    const std::uint64_t mid = gImageBytesRead;
    d = readOne(r.path, DiffKind::Unstaged, "big.png");
    GG_REQUIRE(d && !d->files.empty());
    GG_CHECK_STR_EQ(d->files[0].newImage, "7x9");
    GG_CHECK_STR_EQ(d->files[0].oldImage, "7x9");
    GG_CHECK(gImageBytesRead - mid <= 2 * 1024 * 1024); // the old blob and the file: a prefix of each
}

GG_TEST("diff", "another commit of the same file opens at the top")
{
    const fs::path repo = makeKeepRepo(s);
    const std::string second = s.head(repo);
    std::string changed;
    for (int i = 1; i <= 400; ++i)
        changed += (i % 80 == 40) ? "int line" + std::to_string(i) + " = 2; // again\n" : "int line" + std::to_string(i) + " = 0;\n";
    s.write(repo, "nav.cpp", changed);
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Third"});
    GG_REQUIRE(s.openRepository(repo));
    showFile(s, s.head(repo), "nav.cpp");
    auto& diff = s.session()->diff();
    ctx->WindowFocus("//Diff");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->ItemClick("//Diff/##diff_next_hunk");
    ctx->Yield(3);
    GG_REQUIRE(diff.topLine() > 0);
    showFile(s, second, "nav.cpp");
    ctx->Yield(3);
    GG_CHECK_EQ(diff.topLine(), 0);
}

GG_TEST("diff", "Blame file in a stash view blames at the stash commit; an untracked stash file has it disabled")
{
    const fs::path repo = s.fixture(Recipe::Empty, "stashblame");
    s.write(repo, "tracked.txt", "one\ntwo\n");
    s.write(repo, "staged.txt", "a\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Base"});
    s.write(repo, "tracked.txt", "one\nTWO\n");
    s.write(repo, "staged.txt", "a\nb\n");
    s.git(repo, {"add", "staged.txt"});
    s.write(repo, "fresh.txt", "new\n");
    s.git(repo, {"stash", "push", "-q", "--include-untracked"});
    const std::string stash = s.revParse(repo, "refs/stash");
    const std::string indexCommit = s.revParse(repo, "refs/stash^2");
    GG_REQUIRE(s.openRepository(repo));
    auto files = [&](const char* group, const char* path) {
        return s.child("//Changes", "##files") + "/" + group + "/" + path + "/###file_" + path;
    };
    s.showPanel("Stashes");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Stashes/stash_0/###row"); }));
    ctx->ItemClick("//Stashes/stash_0/###row");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(files("Working tree", "tracked.txt").c_str()); }));
    ctx->ItemClick(files("Working tree", "tracked.txt").c_str());
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->path() == "tracked.txt"; }));
    s.showPanel("Diff");
    ctx->Yield(3);
    s.contextMenu((body(s) + "/###line_1").c_str(), "Blame file");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "tracked.txt" && b->query.commit.hex() == stash;
    }));
    // An index file blames at the index commit (the second parent).
    ctx->ItemClick(files("Index", "staged.txt").c_str());
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->path() == "staged.txt"; }));
    s.showPanel("Diff");
    ctx->Yield(3);
    std::string lineRef;
    GG_REQUIRE(s.waitUntil([&] {
        for (const char* n : {"1", "2", "3", "4"})
            if (s.itemExists((body(s) + "/###line_" + n).c_str())) {
                lineRef = body(s) + "/###line_" + n;
                return true;
            }
        return false;
    }));
    s.contextMenu(lineRef.c_str(), "Blame file");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "staged.txt" && b->query.commit.hex() == indexCommit;
    }));
    // The untracked file: the item is disabled, a click opens nothing.
    ctx->ItemClick("//Stashes/stash_0/###row");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(files("Untracked files", "fresh.txt").c_str()); }));
    ctx->ItemClick(files("Untracked files", "fresh.txt").c_str());
    GG_REQUIRE(s.waitUntil([&] { return file(s) && file(s)->path() == "fresh.txt"; }));
    s.showPanel("Diff");
    ctx->Yield(3);
    ctx->ItemClick((body(s) + "/###line_0").c_str(), ImGuiMouseButton_Right); // one row: no hunk row
    ctx->MenuClick("//$FOCUSED/Blame file");
    ctx->Yield(3);
    const auto& b = s.session()->blame().blame();
    GG_CHECK(b && b->query.path == "staged.txt");
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("diff", "Blame file in the Changes menu of a stash blames at the stash commit; an untracked stash file has it disabled")
{
    const fs::path repo = s.fixture(Recipe::Empty, "stashblamechanges");
    s.write(repo, "tracked.txt", "one\ntwo\n");
    s.write(repo, "staged.txt", "a\n");
    s.git(repo, {"add", "."});
    s.git(repo, {"commit", "-q", "-m", "Base"});
    s.write(repo, "tracked.txt", "one\nTWO\n");
    s.write(repo, "staged.txt", "a\nb\n");
    s.git(repo, {"add", "staged.txt"});
    s.write(repo, "fresh.txt", "new\n");
    s.git(repo, {"stash", "push", "-q", "--include-untracked"});
    const std::string stash = s.revParse(repo, "refs/stash");
    const std::string indexCommit = s.revParse(repo, "refs/stash^2");
    GG_REQUIRE(s.openRepository(repo));
    auto files = [&](const char* group, const char* path) {
        return s.child("//Changes", "##files") + "/" + group + "/" + path + "/###file_" + path;
    };
    s.showPanel("Stashes");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//Stashes/stash_0/###row"); }));
    ctx->ItemClick("//Stashes/stash_0/###row");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(files("Working tree", "tracked.txt").c_str()); }));
    s.contextMenu(files("Working tree", "tracked.txt").c_str(), "Blame file");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "tracked.txt" && b->query.commit.hex() == stash;
    }));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(files("Index", "staged.txt").c_str()); }));
    s.contextMenu(files("Index", "staged.txt").c_str(), "Blame file");
    GG_CHECK(s.waitUntil([&] {
        const auto& b = s.session()->blame().blame();
        return b && b->query.path == "staged.txt" && b->query.commit.hex() == indexCommit;
    }));
    // The untracked file: the item is disabled, a click changes nothing.
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(files("Untracked files", "fresh.txt").c_str()); }));
    ctx->ItemClick(files("Untracked files", "fresh.txt").c_str(), ImGuiMouseButton_Right);
    ctx->MenuClick("//$FOCUSED/Blame file");
    ctx->Yield(3);
    const auto& b = s.session()->blame().blame();
    GG_CHECK(b && b->query.path == "staged.txt");
    ctx->KeyPress(ImGuiKey_Escape);
}

} // namespace ggtest
