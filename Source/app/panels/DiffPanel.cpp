#include "panels/DiffPanel.hpp"

#include "shell/App.hpp"
#include "shell/Theme.hpp"
#include "util/PatchBuilder.hpp"
#include "util/SyntaxHighlight.hpp"
#include "util/Ui.hpp"
#include "shell/Widgets.hpp"
#include <limits>
#include <IconsMaterialSymbols.h>

#include <TextEditor.h>
#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>

namespace ggui {

namespace {

std::string stripCr(const std::string& text)
{
    return !text.empty() && text.back() == '\r' ? text.substr(0, text.size() - 1) : text;
}

// Read-only diff editor. Unlike a plain TextEditor it does not take the keyboard focus when it
// first appears: diffs show up as a side effect of clicks elsewhere (and would close their menus).
class DiffEditor : public TextEditor {
public:
    DiffEditor()
    {
        focusOnEditor = false;
        // The editor leaves its view state uninitialized until its first render, and the first render reads it.
        visibleHeight = 0.0f;
        visibleLines = 0;
        firstVisibleLine = 0;
        lastVisibleLine = 0;
        visibleWidth = 0.0f;
        visibleColumns = 0;
        firstVisibleColumn = 0;
        lastVisibleColumn = 0;
        verticalScrollBarSize = 0.0f;
        horizontalScrollBarSize = 0.0f;
    }

    // Sets the text with syntax colors, the given lines drawn dimmed instead. The colors are
    // computed here (not on the next render, which would overwrite the dimming).
    // `keep`: the same file reloads. Equal text changes nothing; new text keeps the scroll line and the
    // cursor line (cut to the new line count).
    void setContent(const std::string& text, const Language* lang, const std::vector<int>& dimmed, bool keep)
    {
        SetLanguage(lang);
        int line = 0, column = 0, first = 0;
        if (keep) {
            if (GetText() == text)
                return;
            GetMainCursor(line, column);
            first = GetFirstVisibleLine();
        }
        SetText(text);
        for (int l : dimmed)
            if (l >= 0 && l < static_cast<int>(document.size()))
                for (auto& glyph : document[static_cast<size_t>(l)])
                    glyph.color = Color::whitespace; // recolored to the theme's dim color (whitespace is not drawn)
        languageChanged = false; // already colorized by SetText
        if (keep) {
            const int last = std::max(0, GetLineCount() - 1);
            SetCursor(std::min(line, last), column);
            ScrollToLine(std::min(first, last), Scroll::alignTop);
        }
    }
};

// Popup shared by the gutter handles (the editor's own text menu shows the same items).
const ImGuiID kMenuId = ImHashStr("##diff_line_menu");

std::string imageText(const core::DiffFile& f)
{
    auto one = [](const std::string& dims, std::uint64_t size) {
        if (size == 0 && dims.empty())
            return std::string("(none)");
        return (dims.empty() ? std::string("?") : dims) + " (" + std::to_string(size) + " bytes)";
    };
    return one(f.oldImage, f.oldSize) + " " ICON_MS_ARROW_RIGHT_ALT " " + one(f.newImage, f.newSize);
}

// Shown for a conflicted file when the view has no lines to show (never an empty body).
constexpr const char* kConflictNote = "Conflicted file. Use the merge tool or choose a view above.";

// The function context after the closing "@@" of a hunk header (empty when there is none).
std::string hunkContext(const std::string& header)
{
    const size_t close = header.find("@@", 2);
    if (close == std::string::npos)
        return {};
    const size_t b = header.find_first_not_of(" \t\r\n", close + 2);
    if (b == std::string::npos)
        return {};
    return header.substr(b, header.find_last_not_of("\r\n") + 1 - b);
}

} // namespace

DiffPanel::DiffPanel(Session& session) : m_session(session) { }
DiffPanel::~DiffPanel() = default;

core::DiffQuery DiffPanel::queryFor(const Selection& sel, const FileRow& row, const CompareTarget& compare)
{
    core::DiffQuery q;
    q.path = row.path;
    q.oldPath = row.oldPath;
    switch (row.group) {
    case FileGroup::Commit:
        if (compare.kind == CompareTarget::Rev) {
            q.kind = core::DiffKind::Commits;
            q.against = compare.rev;
            q.b = sel.id;
        } else if (compare.kind == CompareTarget::WorkTree) {
            q.kind = core::DiffKind::WorktreeCommit;
            q.b = sel.id;
        } else {
            q.kind = core::DiffKind::Commit;
            q.a = sel.id;
        }
        break;
    case FileGroup::Staged: q.kind = core::DiffKind::Staged; break;
    case FileGroup::Unstaged:
    case FileGroup::Untracked:
    case FileGroup::Conflicted: q.kind = core::DiffKind::Unstaged; break;
    case FileGroup::StashWorktree: q.kind = core::DiffKind::StashWorktree; q.a = sel.id; break;
    case FileGroup::StashIndex: q.kind = core::DiffKind::StashIndex; q.a = sel.id; break;
    case FileGroup::StashUntracked: q.kind = core::DiffKind::StashUntracked; q.a = sel.id; break;
    }
    return q;
}

bool DiffPanel::canCompare() const
{
    // A commit's or stash's file (the working tree and index already compare with HEAD's side);
    // not when the Changes panel already compares the whole commit.
    return m_file && (m_selection.kind == SelKind::Commit || m_selection.kind == SelKind::Stash)
        && m_compare.kind == CompareTarget::None;
}

void DiffPanel::onSelection(const Selection& sel)
{
    m_selection = sel;
    clear();
}

void DiffPanel::clear()
{
    m_file.reset();
    m_diff.reset();
    m_rows.clear();
    m_gapShown.clear();
    m_anchorRow = -1;
    m_full = false;
    m_fileCompareText.clear();
    m_fileCompare = {};
    m_loading = false;
    m_request = 0; // a diff still on its way is for the old selection
    m_viewsDirty = true;
}

void DiffPanel::showFile(const Selection& sel, const FileRow& row, const CompareTarget& compare)
{
    const bool sameFile = m_file && m_file->key() == row.key() && m_selection == sel;
    m_selection = sel;
    m_file = row;
    m_compare = compare;
    if (!sameFile) {
        m_resetScroll = true; // the same path in another commit is another file
        m_gapShown.clear();
        m_anchorRow = -1;
        m_full = false;
        m_fileCompareText.clear();
        m_fileCompare = {};
        m_conflictView = 0;
        m_termView = 0;
    }
    request();
}

void DiffPanel::refreshIfShowing()
{
    if (m_file)
        request();
}

DiffPanel::StagingMode DiffPanel::stagingMode() const
{
    // Only asked while a diff is shown (so there is a file).
    if (m_fileCompare.kind != CompareTarget::None)
        return StagingMode::None;
    // A patch of a cut-off diff would stage only the loaded lines.
    if (m_diff->files.empty() || m_diff->files.front().truncated || m_diff->files.front().linesCut)
        return StagingMode::None;
    // Git refuses a patch without the white space changes.
    if (m_diff->query.whitespace != core::Whitespace::Normal)
        return StagingMode::None;
    if (m_diff->query.kind == core::DiffKind::Unstaged
        && (m_file->group == FileGroup::Unstaged || m_file->group == FileGroup::Untracked))
        return StagingMode::Unstaged;
    if (m_diff->query.kind == core::DiffKind::Staged && m_file->group == FileGroup::Staged)
        return StagingMode::Staged;
    return StagingMode::None;
}

LineSet DiffPanel::selectedLines() const
{
    LineSet set;
    for (int i : selectedRows()) {
        const Row& r = m_rows[static_cast<size_t>(i)];
        if (r.kind == Row::Line)
            set.emplace(r.hunk, r.line);
        else if (r.kind == Row::Hunk)
            for (const auto& l : hunkLines(m_diff->files.front(), r.hunk))
                set.insert(l);
    }
    return set;
}

std::vector<int> DiffPanel::selectedRows() const
{
    std::vector<int> rows;
    const View* v = m_active; // set once the views are built
    const auto sel = v->editor->GetMainCursorSelection();
    if (sel.start.line == sel.end.line && sel.start.column == sel.end.column)
        return rows;
    int a = sel.start.line, b = sel.end.line;
    if (sel.end.column == 0 && b > a)
        --b;
    for (int i = a; i <= b && i < static_cast<int>(v->lines.size()); ++i) {
        const EditorLine& l = v->lines[static_cast<size_t>(i)];
        if ((l.kind == EditorLine::Line || l.kind == EditorLine::Hunk) && (rows.empty() || rows.back() != l.row))
            rows.push_back(l.row);
    }
    return rows;
}

// Every discard path asks here first. `inCommit`: the discard rewrites commits, and Undo restores them.
void DiffPanel::confirmDiscard(const LineSet& lines, bool inCommit, std::function<void()> run)
{
    const core::DiffFile& f = m_diff->files.front();
    size_t changed = 0;
    for (const auto& [h, l] : lines)
        changed += f.hunks[static_cast<size_t>(h)].lines[static_cast<size_t>(l)].origin != ' ';
    Form form;
    form.title = "Discard changes";
    form.message = "Discard " + std::to_string(changed) + (changed == 1 ? " line" : " lines") + " in " + f.path()
        + (inCommit ? " from this commit? The commit and the commits above it are rewritten. Undo restores them."
                    : "? This cannot be undone.");
    form.buttons.push_back({"Discard", [run = std::move(run)](Form&) { run(); }});
    form.buttons.back().danger = true;
    form.buttons.push_back({"Cancel", {}});
    m_session.app().dialogs().open(std::move(form));
}

void DiffPanel::applyLines(const LineSet& lines, StagingAction action)
{
    const core::DiffFile& f = m_diff->files.front();
    auto& actions = m_session.actions();
    switch (action) {
    case StagingAction::Stage:
        actions.applyPatch("stage lines of " + f.path(), buildPatch(f, lines, false), true, false);
        break;
    case StagingAction::Unstage:
        actions.applyPatch("unstage lines of " + f.path(), buildPatch(f, lines, true), true, true);
        break;
    case StagingAction::Discard:
        confirmDiscard(lines, false, [&actions, path = f.path(), patch = buildPatch(f, lines, true)] {
            actions.applyPatch("discard lines of " + path, patch, false, true);
        });
        break;
    }
    m_anchorRow = -1;
}

void DiffPanel::request()
{
    if (!m_file)
        return;
    const auto& settings = m_session.app().settings().data();
    core::DiffQuery q = queryFor(m_selection, *m_file, m_compare);
    if (m_fileCompare.kind != CompareTarget::None && canCompare()) {
        // This file of the commit (or stash) against the revision or the working tree.
        q.a = {};
        q.b = m_selection.id;
        q.against.clear();
        if (m_fileCompare.kind == CompareTarget::WorkTree) {
            q.kind = core::DiffKind::WorktreeCommit;
        } else {
            q.kind = core::DiffKind::Commits;
            q.against = m_fileCompare.rev;
        }
    }
    q.context = settings.diffContext;
    q.whitespace = static_cast<core::Whitespace>(settings.diffWhitespace);
    q.full = m_full;
    if (m_termView > 0 && m_termView <= termSides()) {
        q.kind = core::DiffKind::Term;
        q.a = m_selection.kind == SelKind::Commit ? m_selection.id : core::Oid();
        q.stageB = m_termView - 1;
    }
    if (m_file->group == FileGroup::Conflicted && !m_file->firstClass && m_conflictView > 0) {
        static const int stages[4][2] = {{0, 0}, {1, 2}, {1, 3}, {2, 3}};
        q.kind = core::DiffKind::Stages;
        q.stageA = stages[m_conflictView][0];
        q.stageB = stages[m_conflictView][1];
    }
    // The target is the query without the view options: a same-file reload keeps the editor state.
    m_requestTarget = q;
    m_requestTarget.context = 3;
    m_requestTarget.whitespace = core::Whitespace::Normal;
    m_requestTarget.full = false;
    m_loading = true;
    m_request = m_session.engine().diff(q, kSlot);
}

void DiffPanel::onDiff(const core::DiffEvent& event)
{
    if (event.request != m_request)
        return; // stale
    m_loading = false;
    const bool newFile = !m_diff || m_diff->files.empty() || event.diff->files.empty()
        || m_diff->files[0].path() != event.diff->files[0].path() || m_requestTarget != m_shownTarget;
    m_shownTarget = m_requestTarget;
    m_diff = event.diff;
    m_anchorRow = -1; // the rows change: an old anchor can lie past the new end
    m_resetScroll = m_resetScroll || newFile;
    if (newFile)
        m_unified.reset = m_left.reset = m_right.reset = true;
    buildRows();
    m_viewsDirty = true;
}

void DiffPanel::buildRows()
{
    m_rows.clear();
    if (m_diff->files.empty())
        return;
    const core::DiffFile& f = m_diff->files.front();
    const int total = f.newText ? static_cast<int>(f.newText->size()) : -1;
    int prevNewEnd = 0; // last new-side line shown (1-based)
    int prevOldEnd = 0;
    int gapIndex = 0;
    auto addGap = [&](int newFrom, int newTo, int oldOffset) {
        if (total < 0 || newTo < newFrom)
            return;
        Row g;
        g.kind = Row::Gap;
        g.gap = gapIndex;
        g.gapStart = newFrom;
        g.gapCount = newTo - newFrom + 1;
        g.oldOffset = oldOffset;
        m_rows.push_back(g);
        ++gapIndex;
    };
    for (size_t h = 0; h < f.hunks.size(); ++h) {
        const auto& hunk = f.hunks[h];
        const int newStart = hunk.newLines == 0 ? hunk.newStart + 1 : hunk.newStart;
        addGap(prevNewEnd + 1, newStart - 1, prevOldEnd - prevNewEnd);
        // The hunk row (its function context, if any) sits directly above the first changed line,
        // after the leading context lines. The hunk buttons live in that line's gutter.
        size_t lead = 0;
        while (lead < hunk.lines.size() && hunk.lines[lead].origin == ' ')
            ++lead;
        if (lead == hunk.lines.size())
            lead = 0;
        for (size_t l = 0; l < lead; ++l)
            m_rows.push_back(Row{Row::Line, static_cast<int>(h), static_cast<int>(l)});
        if (!hunkContext(hunk.header).empty())
            m_rows.push_back(Row{Row::Hunk, static_cast<int>(h)});
        for (size_t l = lead; l < hunk.lines.size(); ++l)
            m_rows.push_back(Row{Row::Line, static_cast<int>(h), static_cast<int>(l)});
        prevNewEnd = hunk.newStart + hunk.newLines - (hunk.newLines == 0 ? 0 : 1);
        prevOldEnd = hunk.oldStart + hunk.oldLines - (hunk.oldLines == 0 ? 0 : 1);
    }
    if (!f.hunks.empty() && total >= 0 && !f.truncated && !f.linesCut) // else the dropped lines are changes
        addGap(prevNewEnd + 1, total, prevOldEnd - prevNewEnd);
}

std::string DiffPanel::selectedText() const
{
    // Only code: hunk rows, the "N unchanged lines" placeholders and side-by-side fillers are
    // left out, whatever the selection covers.
    const View* v = m_active;
    if (!v)
        return {};
    const TextEditor& e = *v->editor;
    std::string out;
    for (size_t c = 0; c < e.GetNumberOfCursors(); ++c) {
        const auto sel = e.GetCursorSelection(c);
        if (sel.start.line == sel.end.line && sel.start.column == sel.end.column)
            continue;
        for (int i = sel.start.line; i <= sel.end.line && i < static_cast<int>(v->lines.size()); ++i) {
            if (i == sel.end.line && i > sel.start.line && sel.end.column == 0)
                break; // the selection stops at the start of this line
            const EditorLine::Kind kind = v->lines[static_cast<size_t>(i)].kind;
            if (kind != EditorLine::Line && kind != EditorLine::GapLine)
                continue;
            const int from = i == sel.start.line ? sel.start.column : 0;
            const int to = i == sel.end.line ? sel.end.column : std::numeric_limits<int>::max();
            out += e.GetSectionText(i, from, i, to);
            if (i < sel.end.line)
                out.push_back('\n');
        }
    }
    return out;
}

bool DiffPanel::sideBySideShown() const
{
    if (!m_diff || m_diff->files.empty() || !m_session.app().settings().data().diffSideBySide)
        return false;
    const core::DiffFile& f = m_diff->files.front();
    return !f.binary && !f.submodule && f.oldText && f.newText;
}

const std::vector<int>& DiffPanel::hunkStarts() const
{
    if (m_hunkStartsBuild == m_buildCount && m_hunkStartsSideBySide == sideBySideShown())
        return m_hunkStarts;
    // Per hunk: its first editor line (its first context or changed line; in side by side the
    // first code line on either side).
    std::vector<int> starts(m_diff && !m_diff->files.empty() ? m_diff->files.front().hunks.size() : 0, -1);
    auto scan = [&](const View& v) {
        for (size_t i = 0; i < v.lines.size(); ++i) {
            const EditorLine& l = v.lines[i];
            if ((l.kind != EditorLine::Hunk && l.kind != EditorLine::Line) || l.hunk < 0 || l.hunk >= static_cast<int>(starts.size()))
                continue;
            int& s = starts[static_cast<size_t>(l.hunk)];
            if (s < 0 || static_cast<int>(i) < s)
                s = static_cast<int>(i);
        }
    };
    if (sideBySideShown()) {
        scan(m_left);
        scan(m_right);
    } else {
        scan(m_unified);
    }
    m_hunkStartsBuild = m_buildCount;
    m_hunkStartsSideBySide = sideBySideShown();
    m_hunkStarts = std::move(starts);
    return m_hunkStarts;
}

int DiffPanel::hunkTarget(bool next) const
{
    if (m_viewsDirty || !shownBuilt())
        return -1;
    const View& v = primaryView();
    const int first = v.editor->GetFirstVisibleLine();
    const int last = v.editor->GetLastVisibleLine();
    const bool navValid = m_navSideBySide == sideBySideShown() && m_navLine >= first && m_navLine <= last;
    const int pos = navValid ? m_navLine : first;
    int target = -1;
    for (int start : hunkStarts()) {
        if (start < 0)
            continue;
        if (next && start > pos && (target < 0 || start < target))
            target = start;
        else if (!next && start < pos && start > target)
            target = start;
    }
    return target;
}

void DiffPanel::goToHunk(bool next)
{
    const int target = hunkTarget(next);
    if (target < 0)
        return;
    m_navLine = target;
    m_navSideBySide = sideBySideShown();
    if (sideBySideShown()) {
        m_left.editor->ScrollToLine(target, TextEditor::Scroll::alignTop);
        m_right.editor->ScrollToLine(target, TextEditor::Scroll::alignTop);
    } else {
        m_unified.editor->ScrollToLine(target, TextEditor::Scroll::alignTop);
    }
}

int DiffPanel::topLine() const
{
    return m_viewsDirty || !shownBuilt() ? -1 : (sideBySideShown() ? m_left : m_unified).editor->GetFirstVisibleLine();
}

int DiffPanel::hunkLine(int h) const
{
    const auto& starts = hunkStarts();
    return h >= 0 && h < static_cast<int>(starts.size()) ? starts[static_cast<size_t>(h)] : -1;
}

std::string DiffPanel::selectedText(View& v)
{
    View* saved = m_active;
    m_active = &v;
    std::string text = selectedText();
    m_active = saved;
    return text;
}

void DiffPanel::renderEditor(View& v, const char* id, float width)
{
    // The editor copies its own selection on Ctrl+C / Ctrl+Insert (its condition): replace that with
    // the code only. It copied only if its own window has the keyboard (not its find box or a menu
    // over it), whatever the clipboard held before.
    const ImGuiIO& io = ImGui::GetIO();
    const bool copyKey = io.KeyCtrl && !io.KeyShift && !io.KeyAlt
        && (ImGui::IsKeyPressed(ImGuiKey_C) || ImGui::IsKeyPressed(ImGuiKey_Insert));
    const std::string before = copyKey ? std::string(ImGui::GetClipboardText() ? ImGui::GetClipboardText() : "") : std::string();
    v.editor->Render(id, ImVec2(width, 0));
    const ImGuiWindow* editorWindow = ImGui::GetCurrentWindow()->DC.ChildWindows.back();
    const ImGuiWindow* nav = ImGui::GetCurrentContext()->NavWindow;
    if (copyKey && nav == editorWindow) {
        // Nothing selected: the editor copied the cursor line, leave the clipboard as it was.
        const std::string text = selectedText(v);
        ImGui::SetClipboardText((text.empty() ? before : text).c_str());
    }
    // A cut is a copy of the code (the editor is read-only, see draw()), into the focused editor's view.
    if (m_cutKey && v.focused) {
        const std::string text = selectedText(v);
        if (!text.empty())
            ImGui::SetClipboardText(text.c_str());
    }
    while (nav && nav != editorWindow)
        nav = nav->ParentWindow;
    v.focused = nav != nullptr;
}

DiffPanel::View& DiffPanel::primaryView()
{
    return m_session.app().settings().data().diffSideBySide ? m_left : m_unified;
}

const DiffPanel::View& DiffPanel::primaryView() const
{
    return sideBySideShown() ? m_left : m_unified;
}

void DiffPanel::setupView(View& v, Side side)
{
    if (!v.editor) {
        v.editor = std::make_unique<DiffEditor>();
        v.editor->SetReadOnlyEnabled(true);
        v.editor->SetShowLineNumbersEnabled(false);
        v.editor->SetShowMatchingBrackets(false);
        v.editor->SetShowScrollbarMiniMapEnabled(false);
        v.editor->SetShowPanScrollIndicatorEnabled(false);
        v.editor->SetShowWhitespacesEnabled(false);
        v.editor->SetTextContextMenuCallback([this, &v](int line, int) {
            // Right-click on a line outside the selection selects that line first.
            if (ImGui::IsWindowAppearing()) {
                m_active = &v;
                const auto rows = selectedRows();
                if (line >= 0 && line < static_cast<int>(v.lines.size())) {
                    const int row = v.lines[static_cast<size_t>(line)].row;
                    const bool inside = std::find(rows.begin(), rows.end(), row) != rows.end();
                    if (!inside && v.lines[static_cast<size_t>(line)].kind != EditorLine::Filler
                        && v.editor->GetMainCursorSelection().start.line == v.editor->GetMainCursorSelection().end.line)
                        v.editor->SelectLine(line);
                }
            }
            drawMenuItems();
        });
        v.editor->SetLineDecorator(side == Side::Unified ? -14.0f : -9.0f,
            [this, &v](TextEditor::Decorator& d) { drawGutter(v, d.line, d.width, d.height); });
    }
    v.side = side;
    v.lines.clear();
    v.firstLine.assign(m_rows.size(), -1);
    v.lastLine.assign(m_rows.size(), -1);
}

void DiffPanel::finishView(View& v, const std::string& text)
{
    const bool keep = !v.reset; // the same file reloads: keep the editor state
    v.reset = false;
    // A final newline keeps whole-line selections (and copies) of the last line complete.
    // Hunk rows (function context) are drawn dimmed.
    std::vector<int> hunkRows;
    for (size_t i = 0; i < v.lines.size(); ++i)
        if (v.lines[i].kind == EditorLine::Hunk)
            hunkRows.push_back(static_cast<int>(i));
    static_cast<DiffEditor&>(*v.editor).setContent(text + "\n", languageFor(m_file->path), hunkRows, keep);
    v.editor->ClearMarkers();
    const Palette& p = theme().palette();
    for (size_t i = 0; i < v.lines.size(); ++i) {
        const EditorLine& l = v.lines[i];
        ImU32 bg = 0;
        if (l.kind == EditorLine::Hunk)
            bg = withAlpha(p.hunkHeader, 40);
        else if (l.kind == EditorLine::Filler)
            bg = withAlpha(p.dim, 24);
        else if (l.origin == '+')
            bg = p.addedBg;
        else if (l.origin == '-')
            bg = p.removedBg;
        if (bg)
            v.editor->AddMarker(static_cast<int>(i), 0, bg, "", "");
    }
    for (size_t i = 0; i < v.lines.size(); ++i) {
        const int row = v.lines[i].row;
        if (row < 0)
            continue;
        auto& first = v.firstLine[static_cast<size_t>(row)];
        if (first < 0)
            first = static_cast<int>(i);
        v.lastLine[static_cast<size_t>(row)] = static_cast<int>(i);
    }
}

void DiffPanel::buildViews()
{
    m_viewsDirty = false;
    ++m_buildCount;
    m_unifiedBuilt = m_splitBuilt = false;
    buildShown();
}

// Builds the text of the shown view only, when it is not built yet (the other view waits for a switch).
void DiffPanel::buildShown()
{
    const bool split = sideBySideShown();
    if (split ? m_splitBuilt : m_unifiedBuilt)
        return;
    m_navLine = -1;
    const core::DiffFile& f = m_diff->files.front();
    const auto palette = editorPalette();
    // A gap: the lines revealed from its top, the placeholder for the rest, the lines revealed
    // from its bottom.
    auto gapLines = [&](const Row& r, auto&& emit) {
        const GapShown g = gapShown(r.gap);
        const int top = g.all ? r.gapCount : std::min(g.top, r.gapCount);
        const int bottom = g.all ? 0 : std::min(g.bottom, r.gapCount - top);
        auto line = [&](int k) {
            const int newNo = r.gapStart + k;
            // The file may have changed since the hunks were read.
            if (!f.newText || newNo < 1 || static_cast<size_t>(newNo) > f.newText->size())
                return;
            EditorLine l{EditorLine::GapLine};
            l.gap = r.gap;
            l.newNo = newNo;
            l.oldNo = newNo + r.oldOffset;
            emit(l, stripCr((*f.newText)[static_cast<size_t>(newNo - 1)]));
        };
        for (int k = 0; k < top; ++k)
            line(k);
        if (top + bottom < r.gapCount) {
            EditorLine l{EditorLine::GapHidden};
            l.gap = r.gap;
            emit(l, "\xe2\x8b\xaf " + std::to_string(r.gapCount - top - bottom) + " unchanged lines");
        }
        for (int k = r.gapCount - bottom; k < r.gapCount; ++k)
            line(k);
    };

    if (!split) {
        // Unified: one line per row (gaps: revealed lines + a placeholder).
        setupView(m_unified, Side::Unified);
        std::string text;
        auto emitU = [&](EditorLine l, const std::string& t) {
            m_unified.lines.push_back(l);
            text += t;
            text.push_back('\n');
        };
        for (size_t i = 0; i < m_rows.size(); ++i) {
            const Row& r = m_rows[i];
            if (r.kind == Row::Gap) {
                gapLines(r, [&](EditorLine l, const std::string& t) { l.row = static_cast<int>(i); emitU(l, t); });
            } else if (r.kind == Row::Hunk) {
                // Only the function context (after the closing "@@"): no range text anywhere in the
                // editor, so it can never be selected or copied.
                EditorLine l{EditorLine::Hunk, static_cast<int>(i), r.hunk};
                emitU(l, hunkContext(f.hunks[static_cast<size_t>(r.hunk)].header));
            } else {
                const auto& hl = f.hunks[static_cast<size_t>(r.hunk)].lines[static_cast<size_t>(r.line)];
                EditorLine l{EditorLine::Line, static_cast<int>(i), r.hunk, r.line};
                l.origin = hl.origin;
                l.oldNo = hl.oldNo;
                l.newNo = hl.newNo;
                emitU(l, stripCr(hl.text));
            }
        }
        if (!text.empty())
            text.pop_back();
        m_unified.editor->SetPalette(palette);
        finishView(m_unified, text);
        m_unifiedBuilt = true;
    } else {
        // Side by side: removed lines left, added lines right, aligned with filler lines.
        setupView(m_left, Side::Left);
        setupView(m_right, Side::Right);
        std::string left, right;
        auto emitBoth = [&](const EditorLine& l, const EditorLine& r, const std::string& lt, const std::string& rt) {
            m_left.lines.push_back(l);
            m_right.lines.push_back(r);
            left += lt;
            left.push_back('\n');
            right += rt;
            right.push_back('\n');
        };
        for (size_t i = 0; i < m_rows.size();) {
            const Row& r = m_rows[i];
            if (r.kind == Row::Gap) {
                gapLines(r, [&](EditorLine l, const std::string& t) { l.row = static_cast<int>(i); emitBoth(l, l, t, t); });
                ++i;
                continue;
            }
            if (r.kind == Row::Hunk) {
                // Only code: the gap placeholders already mark what lies between hunks.
                ++i;
                continue;
            }
            const auto& lines = f.hunks[static_cast<size_t>(r.hunk)].lines;
            auto lineOf = [&](size_t row) {
                const Row& x = m_rows[row];
                const auto& hl = lines[static_cast<size_t>(x.line)];
                EditorLine l{EditorLine::Line, static_cast<int>(row), x.hunk, x.line};
                l.origin = hl.origin;
                l.oldNo = hl.oldNo;
                l.newNo = hl.newNo;
                return std::make_pair(l, stripCr(hl.text));
            };
            if (lines[static_cast<size_t>(r.line)].origin == ' ') {
                const auto [l, t] = lineOf(i);
                emitBoth(l, l, t, t);
                ++i;
                continue;
            }
            // A block of changes: '-' rows then '+' rows (in any order), paired line by line.
            std::vector<size_t> removed, added;
            size_t j = i;
            while (j < m_rows.size() && m_rows[j].kind == Row::Line && m_rows[j].hunk == r.hunk
                && lines[static_cast<size_t>(m_rows[j].line)].origin != ' ') {
                (lines[static_cast<size_t>(m_rows[j].line)].origin == '-' ? removed : added).push_back(j);
                ++j;
            }
            for (size_t k = 0; k < std::max(removed.size(), added.size()); ++k) {
                std::pair<EditorLine, std::string> a{EditorLine{EditorLine::Filler}, ""}, b{EditorLine{EditorLine::Filler}, ""};
                if (k < removed.size())
                    a = lineOf(removed[k]);
                if (k < added.size())
                    b = lineOf(added[k]);
                emitBoth(a.first, b.first, a.second, b.second);
            }
            i = j;
        }
        if (!left.empty()) {
            left.pop_back();
            right.pop_back();
        }
        m_left.editor->SetPalette(palette);
        m_right.editor->SetPalette(palette);
        finishView(m_left, left);
        finishView(m_right, right);
        m_splitBuilt = true;
    }
    // The selection must not belong to a view that is not built (its text is old).
    if (!m_active || (m_active == &m_unified ? !m_unifiedBuilt : !m_splitBuilt))
        m_active = &primaryView();
}

void DiffPanel::selectRows(View& v, int row, bool extend)
{
    m_active = &v;
    if (!extend || m_anchorRow < 0 || m_anchorRow >= static_cast<int>(v.firstLine.size()))
        m_anchorRow = row;
    const int a = std::min(m_anchorRow, row), b = std::max(m_anchorRow, row);
    int first = -1, last = -1;
    for (int r = a; r <= b; ++r) {
        if (v.firstLine[static_cast<size_t>(r)] < 0)
            continue;
        if (first < 0)
            first = v.firstLine[static_cast<size_t>(r)];
        last = v.lastLine[static_cast<size_t>(r)];
    }
    if (first >= 0)
        v.editor->SelectLines(first, last);
}

void DiffPanel::drawGutter(View& v, int index, float width, float height)
{
    if (index >= static_cast<int>(v.lines.size())) // the editor's last line, after the final newline
        return;
    const EditorLine& l = v.lines[static_cast<size_t>(index)];
    const core::DiffFile& f = m_diff->files.front();
    const Palette& p = theme().palette();
    // Stable IDs directly under the editor window ("###line_4"), not under the editor's per-line ID.
    ImGui::PushOverrideID(ImGui::GetCurrentWindow()->ID);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const bool primary = v.side != Side::Right;
    const bool free = m_session.actions().busy().empty();
    // `toRow` >= 0: the handle selects the rows l.row..toRow (the changes of a hunk).
    auto handle = [&](const char* id, float w, int toRow = -1) {
        auto select = [&](bool extend) {
            selectRows(v, l.row, extend);
            if (toRow > l.row)
                selectRows(v, toRow, true);
        };
        ImGui::InvisibleButton(id, ImVec2(std::max(1.0f, w), height));
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left))
            select(ImGui::GetIO().KeyShift);
        const bool byKey = contextMenuKeyPressed();
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right) || byKey) {
            m_active = &v;
            const auto rows = selectedRows();
            if (std::find(rows.begin(), rows.end(), l.row) == rows.end())
                select(false);
            if (byKey)
                openPopupBelowItem(kMenuId);
            else
                ImGui::OpenPopupEx(kMenuId);
        }
    };
    char nums[40] = {};
    switch (l.kind) {
    case EditorLine::Line:
    case EditorLine::GapLine: {
        auto num = [](int n) { return n > 0 ? std::to_string(n) : std::string(); };
        const char mark = l.kind == EditorLine::GapLine ? ' ' : l.origin;
        if (v.side == Side::Unified)
            std::snprintf(nums, sizeof(nums), "%5s %5s %c", num(l.oldNo).c_str(), num(l.newNo).c_str(), mark);
        else
            std::snprintf(nums, sizeof(nums), "%5s %c", num(v.side == Side::Left ? l.oldNo : l.newNo).c_str(), mark);
        // The first changed line of a hunk (unified view) carries the hunk's buttons and handle.
        bool firstChange = l.kind == EditorLine::Line && v.side == Side::Unified && l.origin != ' ';
        if (firstChange) {
            const auto& before = f.hunks[static_cast<size_t>(l.hunk)].lines;
            for (int k = 0; k < l.line && firstChange; ++k)
                firstChange = before[static_cast<size_t>(k)].origin == ' ';
        }
        char hid[48];
        if (l.kind == EditorLine::Line && !firstChange) {
            std::snprintf(hid, sizeof(hid), "###line_%d", l.row);
            handle(hid, width);
        }
        const ImU32 color = l.origin == '+' ? p.added : l.origin == '-' ? p.removed : p.lineNumber;
        dl->AddText(pos, color, nums);
        const auto& hl = l.hunk < 0 ? nullptr
            : &f.hunks[static_cast<size_t>(l.hunk)].lines[static_cast<size_t>(l.line)];
        if (hl && hl->noNewline) {
            dl->AddText(ImVec2(pos.x + width - ImGui::CalcTextSize("\\").x, pos.y), p.dim, "\\");
            if (itemHoveredForTooltip())
                tooltip("No newline at end of file");
        }
        if (!firstChange)
            break;
        const StagingMode mode = stagingMode();
        const bool commitMode = m_selection.kind == SelKind::Commit && m_diff->query.kind == core::DiffKind::Commit
            && m_diff->query.whitespace == core::Whitespace::Normal;
        const int count = mode == StagingMode::Unstaged ? 2 : mode == StagingMode::Staged || commitMode ? 1 : 0;
        // The buttons sit in the number column that is blank on this line: the old number of an
        // added line, the new number of a removed line. Each button is half a 5-character column.
        const float cw = ImGui::CalcTextSize("0").x;
        const float button = cw * 2.5f;
        const float bx0 = l.origin == '+' ? 0.0f : cw * 6.0f;
        const float bx1 = bx0 + button * static_cast<float>(count);
        // The line handle covers the number column of this line. The hunk handle covers the rest
        // of the gutter right of the buttons and of that column, mark column included.
        const float lineX = l.origin == '+' ? cw * 6.0f : 0.0f, lineW = cw * 5.0f;
        const float hunkX = std::max(bx1, lineX + lineW), hunkW = width - hunkX;
        ImGui::SetCursorScreenPos(ImVec2(pos.x + lineX, pos.y));
        std::snprintf(hid, sizeof(hid), "###line_%d", l.row);
        handle(hid, lineW);
        ImGui::SetCursorScreenPos(ImVec2(pos.x + hunkX, pos.y));
        std::snprintf(hid, sizeof(hid), "###hunk_%d", l.hunk);
        const auto& hunkText = f.hunks[static_cast<size_t>(l.hunk)].lines;
        int lastChange = l.line;
        for (int k = l.line; k < static_cast<int>(hunkText.size()); ++k)
            if (hunkText[static_cast<size_t>(k)].origin != ' ')
                lastChange = k;
        handle(hid, hunkW, l.row + lastChange - l.line);
        if (itemHoveredForTooltip())
            tooltip("Select hunk");
        ImGui::SetCursorScreenPos(ImVec2(pos.x + bx0, pos.y));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(1.0f, 0.0f));
        ImGui::BeginDisabled(!free || f.linesCut);
        bool placed = false;
        auto iconButton = [&](const char* icon, const char* name, const char* tip) {
            if (placed)
                ImGui::SameLine(0, 0);
            placed = true;
            char label[64];
            std::snprintf(label, sizeof(label), "%s###%s_hunk_%d", icon, name, l.hunk);
            // One text line tall, so the glyph keeps the editor line's baseline.
            const bool clicked = ImGui::Button(label, ImVec2(button, ImGui::GetTextLineHeight()));
            if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
                tooltip("%s", tip);
            return clicked;
        };
        if (mode == StagingMode::Unstaged) {
            if (iconButton(ICON_MS_ADD, "stage", "Stage hunk"))
                applyLines(hunkLines(f, l.hunk), StagingAction::Stage);
            if (iconButton(ICON_MS_UNDO, "discard", "Discard hunk"))
                applyLines(hunkLines(f, l.hunk), StagingAction::Discard);
        } else if (mode == StagingMode::Staged) {
            if (iconButton(ICON_MS_REMOVE, "unstage", "Unstage hunk"))
                applyLines(hunkLines(f, l.hunk), StagingAction::Unstage);
        } else if (commitMode) {
            if (iconButton(ICON_MS_UNDO, "discard", "Discard hunk"))
                confirmDiscard(hunkLines(f, l.hunk), true, [&actions = m_session.actions(), id = m_selection.id,
                                                         patch = buildPatch(f, hunkLines(f, l.hunk), false)] {
                    actions.moveChanges(id, Actions::MoveTo::Discard, {}, patch);
                });
        }
        ImGui::EndDisabled();
        ImGui::PopStyleVar();
        break;
    }
    case EditorLine::Hunk: {
        // The function context only: a click target, no buttons (they are on the first change).
        char hid[48];
        std::snprintf(hid, sizeof(hid), "###hunkctx_%d", l.hunk);
        handle(hid, width);
        break;
    }
    case EditorLine::GapHidden:
        if (primary) {
            // Two halves: more lines below the hunk above, more lines above the hunk below. The gap
            // before the first hunk has only the second; the one after the last only the first.
            const bool first = l.row == 0;
            const bool last = l.row + 1 == static_cast<int>(m_rows.size());
            const int buttons = (first ? 0 : 1) + (last ? 0 : 1);
            const float w = buttons == 2 ? (width - ImGui::GetStyle().ItemSpacing.x) * 0.5f : width;
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(1.0f, 0.0f));
            auto expand = [&](const char* icon, const char* id, const char* tip, int GapShown::*side) {
                if (ImGui::Button((std::string(icon) + "###" + id + std::to_string(l.gap)).c_str(),
                        ImVec2(std::max(1.0f, w), ImGui::GetTextLineHeight()))) {
                    auto& shown = m_gapShown[l.gap];
                    if (ImGui::GetIO().KeyShift)
                        shown.all = true;
                    else
                        shown.*side += 10;
                    m_viewsDirty = true;
                }
                if (itemHoveredForTooltip())
                    tooltip("%s", tip);
            };
            if (!first)
                expand(ICON_MS_KEYBOARD_ARROW_UP, "expand_up_", "Show 10 more lines above (Shift+click: all)",
                    &GapShown::top);
            if (!first && !last)
                ImGui::SameLine();
            if (!last)
                expand(ICON_MS_KEYBOARD_ARROW_DOWN, "expand_down_", "Show 10 more lines below (Shift+click: all)",
                    &GapShown::bottom);
            ImGui::PopStyleVar();
        }
        break;
    case EditorLine::Filler:
        break;
    }
    ImGui::PopID();
}
void DiffPanel::drawToolbar()
{
    auto& settings = m_session.app().settings();
    auto& d = settings.data();
    // The controls flow like words: one that does not fit starts the next line (the panel never
    // scrolls sideways).
    const float em = ImGui::GetFontSize();
    const ImGuiStyle& style = ImGui::GetStyle();
    const char* views[] = {"Unified", "Side by side"};
    int view = d.diffSideBySide ? 1 : 0;
    ImGui::SetNextItemWidth(comboWidth({views[0], views[1]}));
    if (ImGui::Combo("##diff_view", &view, views, 2)) {
        d.diffSideBySide = view == 1;
        Settings::markViewDirty();
    }
    const char* ws[] = {"Whitespace: normal", "Whitespace: ignore changes", "Whitespace: ignore all"};
    const float wsWidth = comboWidth({ws[0], ws[1], ws[2]});
    sameLineIfFits(wsWidth);
    ImGui::SetNextItemWidth(wsWidth);
    if (ImGui::Combo("##diff_ws", &d.diffWhitespace, ws, 3)) {
        Settings::markViewDirty();
        request();
    }
    // Context lines: a narrow number field (typing works) with its own icon -/+ (Ctrl: by 5).
    const float number = ImGui::CalcTextSize("100").x + style.FramePadding.x * 2.0f;
    const float square = ImGui::GetFrameHeight();
    sameLineIfFits(labelledWidth(number, "Context") + (style.ItemSpacing.x + square) * 2);
    ImGui::SetNextItemWidth(number);
    bool contextChanged = ImGui::InputInt("Context##diff_context", &d.diffContext, 0, 0);
    const int step = ImGui::GetIO().KeyCtrl ? 5 : 1;
    ImGui::SameLine();
    if (iconButton(ICON_MS_REMOVE, "##diff_context_dec", ImVec2(square, square))) {
        d.diffContext -= step;
        contextChanged = true;
    }
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Fewer context lines (Ctrl+click: 5)");
    ImGui::SameLine(0, style.ItemInnerSpacing.x);
    if (iconButton(ICON_MS_ADD, "##diff_context_inc", ImVec2(square, square))) {
        d.diffContext += step;
        contextChanged = true;
    }
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("More context lines (Ctrl+click: 5)");
    if (contextChanged) {
        d.diffContext = std::clamp(d.diffContext, 0, 100);
        Settings::markViewDirty();
        request();
    }
    // Hunk navigation: scrolls the next / previous hunk to the top (Alt+Down / Alt+Up).
    sameLineIfFits(square * 2 + style.ItemInnerSpacing.x);
    ImGui::BeginDisabled(hunkTarget(false) < 0);
    if (iconButton(ICON_MS_KEYBOARD_ARROW_UP, "##diff_prev_hunk", ImVec2(square, square)))
        goToHunk(false);
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Previous hunk (Alt+Up)");
    ImGui::SameLine(0, style.ItemInnerSpacing.x);
    ImGui::BeginDisabled(hunkTarget(true) < 0);
    if (iconButton(ICON_MS_KEYBOARD_ARROW_DOWN, "##diff_next_hunk", ImVec2(square, square)))
        goToHunk(true);
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Next hunk (Alt+Down)");
    if (const int sides = termSides(); sides > 0) {
        // First-class conflict: the raw markers, or what one side changed against the base.
        std::vector<std::string> terms{"Raw markers"};
        for (int k = 1; k <= sides; ++k)
            terms.push_back("Base " ICON_MS_ARROW_RIGHT_ALT " side " + std::to_string(k));
        float termWidth = comboWidth({terms[0].c_str()});
        for (const std::string& t : terms)
            termWidth = std::max(termWidth, comboWidth({t.c_str()}));
        sameLineIfFits(termWidth);
        ImGui::SetNextItemWidth(termWidth);
        if (ImGui::BeginCombo("##term_view", terms[static_cast<size_t>(std::clamp(m_termView, 0, sides))].c_str())) {
            for (int k = 0; k <= sides; ++k)
                if (selectable(terms[static_cast<size_t>(k)].c_str(), k == m_termView)) {
                    m_termView = k;
                    request();
                }
            ImGui::EndCombo();
        }
    }
    if (m_file && m_file->group == FileGroup::Conflicted && !m_file->firstClass) {
        const char* stageViews[] = {"Working tree", "Base " ICON_MS_ARROW_RIGHT_ALT " ours", "Base " ICON_MS_ARROW_RIGHT_ALT " theirs", "Ours " ICON_MS_ARROW_RIGHT_ALT " theirs"};
        const float stageWidth = comboWidth({stageViews[0], stageViews[1], stageViews[2], stageViews[3]});
        sameLineIfFits(stageWidth);
        ImGui::SetNextItemWidth(stageWidth);
        if (ImGui::Combo("##conflict_view", &m_conflictView, stageViews, 4))
            request();
    }
    // This file only; the Changes panel's "Compare with" switches the whole commit. It takes the
    // rest of the line (at least 6 em), leaving room for "loading..." while it shows.
    const float loading = m_loading ? ImGui::CalcTextSize("loading...").x + ImGui::GetStyle().ItemSpacing.x : 0.0f;
    sameLineIfFits(em * 6 + loading);
    ImGui::BeginDisabled(!canCompare());
    ImGui::SetNextItemWidth(std::max(em * 6, ImGui::GetContentRegionAvail().x - loading));
    if (compareWithField("##diff_compare_with", m_fileCompareText)) {
        const CompareTarget target = CompareTarget::parse(m_fileCompareText);
        if (target != m_fileCompare) {
            m_fileCompare = target;
            m_gapShown.clear();
            request();
        }
    }
    ImGui::EndDisabled();
    if (m_loading) {
        ImGui::SameLine();
        ImGui::TextDisabled("loading...");
    }
}

void DiffPanel::drawPlaceholder(const core::DiffFile& f)
{
    const Palette& p = theme().palette();
    auto info = [](const std::string& text, const std::string& id) { plainText(text, id); };
    if (f.oldMode && f.newMode && f.oldMode != f.newMode) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.hunkHeader);
        info("Mode changed " + modeText(f.oldMode) + " " ICON_MS_ARROW_RIGHT_ALT " " + modeText(f.newMode), "diff_mode");
        ImGui::PopStyleColor();
    }
    if (f.submodule) {
        const core::SubmoduleDiff& sd = f.submoduleDiff;
        std::string range;
        if (sd.oldId.isNull())
            range = sd.newId.shortHex(10) + " (new submodule)";
        else if (sd.newId.isNull())
            range = sd.oldId.shortHex(10) + " (deleted)";
        else
            range = sd.oldId.shortHex(10) + " " ICON_MS_ARROW_RIGHT_ALT " " + sd.newId.shortHex(10);
        info(std::string(ICON_MS_ACCOUNT_TREE " Submodule ") + f.path() + ": Subproject commit " + range,
            "diff_submodule");
        auto list = [&](const char* title, const char* id, const std::vector<core::SubmoduleCommit>& commits,
                        bool more) {
            if (commits.empty())
                return;
            ImGui::PushStyleColor(ImGuiCol_Text, p.hunkHeader);
            info(title, id);
            ImGui::PopStyleColor();
            for (size_t i = 0; i < commits.size(); ++i)
                info("    " + commits[i].shortId + "  " + commits[i].subject, std::string(id) + "_" + std::to_string(i));
            if (more)
                info("    " "\xE2\x80\xA6" "more", std::string(id) + "_more");
        };
        list("Commits added", "diff_submodule_added", sd.added, sd.addedMore);
        list("Commits removed", "diff_submodule_removed", sd.removed, sd.removedMore);
        if (sd.dirty) {
            ImGui::PushStyleColor(ImGuiCol_Text, p.conflict);
            info("(dirty) The submodule has modified or untracked content.", "diff_submodule_dirty");
            ImGui::PopStyleColor();
        }
        if (!sd.initialized && !sd.oldId.isNull() && !sd.newId.isNull())
            ImGui::TextDisabled("The submodule is not initialized: its commits are not listed.");
        else if (sd.commitsMissing)
            ImGui::TextDisabled("Commits missing in the local submodule: fetch in the submodule to list them.");
    } else if (f.binary && f.image) {
        info(std::string(ICON_MS_DATASET " Image ") + f.path() + ": " + imageText(f), "diff_image");
    } else if (f.binary) {
        info(std::string(ICON_MS_DESCRIPTION " Binary file ") + f.path() + ": " + std::to_string(f.oldSize)
                + " " ICON_MS_ARROW_RIGHT_ALT " " + std::to_string(f.newSize) + " bytes",
            "diff_binary");
    }
    if (f.truncated) {
        ImGui::TextDisabled("Large diff: only the first lines are shown.");
        ImGui::SameLine();
        if (smallButton(ICON_MS_DOWNLOAD, "Load full diff##load_full")) {
            m_full = true;
            request();
        }
    }
    if (f.linesCut)
        ImGui::TextDisabled("Long lines are shortened; stage the whole file from the file list.");
}

void DiffPanel::drawMenuItems()
{
    const std::string text = selectedText();
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy", "Ctrl+C", false, !text.empty()))
        ImGui::SetClipboardText(text.c_str());
    // A stash commit holds the tracked files; an untracked file lives in another commit of the stash.
    const bool untrackedStash = m_file && m_file->group == FileGroup::StashUntracked;
    if (menuItem(ICON_MS_PERSON_SEARCH, "Blame file", nullptr, false, m_file && m_file->kind != core::ChangeKind::Deleted && !untrackedStash)) {
        core::Oid at;
        if (m_selection.kind == SelKind::Commit || m_selection.kind == SelKind::Stash)
            at = m_selection.kind == SelKind::Stash ? stashBlameCommit(*m_session.snapshot(), m_selection.id, m_file->group) : m_selection.id;
        m_session.blameFile(m_file->path, at);
    }
    if (untrackedStash && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("An untracked file of a stash has no blame.");
    const StagingMode mode = stagingMode();
    const bool free = m_session.actions().busy().empty();
    const LineSet lines = selectedLines();
    bool changes = false;
    LineSet hunks; // every line of the hunks the selection touches
    int lastHunk = -1; // `lines` is ordered by hunk: add each hunk once
    for (const auto& [h, l] : lines) {
        changes = changes || m_diff->files.front().hunks[static_cast<size_t>(h)].lines[static_cast<size_t>(l)].origin != ' ';
        if (h != lastHunk)
            for (const auto& hl : hunkLines(m_diff->files.front(), h))
                hunks.insert(hl);
        lastHunk = h;
    }
    if (mode == StagingMode::Unstaged) {
        ImGui::Separator();
        if (menuItem(ICON_MS_ADD, "Stage line(s)", nullptr, false, free && changes))
            applyLines(lines, StagingAction::Stage);
        if (menuItem(ICON_MS_UNDO, "Discard line(s)", nullptr, false, free && changes))
            applyLines(lines, StagingAction::Discard);
        if (menuItem(ICON_MS_ADD, "Stage hunk(s)", nullptr, false, free && !hunks.empty()))
            applyLines(hunks, StagingAction::Stage);
        if (menuItem(ICON_MS_UNDO, "Discard hunk(s)", nullptr, false, free && !hunks.empty()))
            applyLines(hunks, StagingAction::Discard);
    } else if (mode == StagingMode::Staged) {
        ImGui::Separator();
        if (menuItem(ICON_MS_REMOVE, "Unstage line(s)", nullptr, false, free && changes))
            applyLines(lines, StagingAction::Unstage);
        if (menuItem(ICON_MS_REMOVE, "Unstage hunk(s)", nullptr, false, free && !hunks.empty()))
            applyLines(hunks, StagingAction::Unstage);
    }
    const bool hidesWhitespace = m_diff->query.whitespace != core::Whitespace::Normal;
    if (hidesWhitespace) {
        ImGui::Separator();
        ImGui::TextDisabled("White space changes are hidden: no line or hunk change is possible.");
    }
    // History editing on the selected lines of a commit's change.
    if (!hidesWhitespace && m_selection.kind == SelKind::Commit && m_diff->query.kind == core::DiffKind::Commit) {
        ImGui::Separator();
        if (m_diff->files.front().linesCut)
            ImGui::TextDisabled("Long lines are shortened: no line or hunk change is possible.");
        const std::string patch = changes ? buildPatch(m_diff->files.front(), lines, false) : std::string();
        const bool can = free && !patch.empty();
        const core::Oid id = m_selection.id;
        auto& actions = m_session.actions();
        // HEAD has no child to take the lines: they go to the working tree instead.
        if (id == m_session.snapshot()->head) {
            if (menuItem(ICON_MS_ARROW_UPWARD, "Move line(s) to working tree", nullptr, false, can))
                actions.moveChanges(id, Actions::MoveTo::WorkingTree, {}, patch);
        } else if (menuItem(ICON_MS_ARROW_UPWARD, "Move line(s) to child", nullptr, false, can))
            actions.moveChanges(id, Actions::MoveTo::Child, {}, patch);
        if (menuItem(ICON_MS_ARROW_DOWNWARD, "Move line(s) to parent", nullptr, false, can))
            actions.moveChanges(id, Actions::MoveTo::Parent, {}, patch);
        if (menuItem(ICON_MS_MY_LOCATION, "Move line(s) to active commit", nullptr, false, can))
            actions.moveChanges(id, Actions::MoveTo::Active, {}, patch);
        ImGui::Separator();
        const bool canRevert = can && !m_session.snapshot()->headUnborn;
        if (menuItem(ICON_MS_SETTINGS_BACKUP_RESTORE, "Revert line(s)###revert", nullptr, false, canRevert))
            actions.revertChanges(id, {}, patch, true);
        if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
            tooltip("%s", "A new commit on HEAD that undoes the selected lines of this change. Text conflicts become first-class conflicts.");
        if (menuItem(ICON_MS_SETTINGS_BACKUP_RESTORE, "Revert line(s) (no commit)###revert_no_commit", nullptr, false, canRevert))
            actions.revertChanges(id, {}, patch, false);
        if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
            tooltip("%s", "Undo the selected lines of this change in the index and working tree, without committing. Conflicts stop as in a revert.");
        if (menuItem(ICON_MS_UNDO, "Discard line(s)", nullptr, false, can))
            confirmDiscard(lines, true, [&actions, id, patch] { actions.moveChanges(id, Actions::MoveTo::Discard, {}, patch); });
        const std::string hunkPatch = hunks.empty() ? std::string() : buildPatch(m_diff->files.front(), hunks, false);
        if (menuItem(ICON_MS_UNDO, "Discard hunk(s)", nullptr, false, free && !hunkPatch.empty()))
            confirmDiscard(hunks, true, [&actions, id, hunkPatch] { actions.moveChanges(id, Actions::MoveTo::Discard, {}, hunkPatch); });
    }
}

void DiffPanel::drawUnified()
{
    if (m_resetScroll) {
        m_unified.editor->ScrollToLine(0, TextEditor::Scroll::alignTop);
        m_navLine = -1;
        m_resetScroll = false;
    }
    ImGui::PushFont(theme().monoFont(), 0.0f);
    renderEditor(m_unified, "##diff_body", 0.0f);
    ImGui::PopFont();
}

void DiffPanel::drawSideBySide()
{
    if (m_resetScroll) {
        m_left.editor->ScrollToLine(0, TextEditor::Scroll::alignTop);
        m_right.editor->ScrollToLine(0, TextEditor::Scroll::alignTop);
        m_resetScroll = false;
    }
    ImGui::BeginChild("##diff_body", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PushFont(theme().monoFont(), 0.0f);
    const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
    ImGuiWindow* parent = ImGui::GetCurrentWindow();
    renderEditor(m_left, "##sbs_left", half);
    ImGuiWindow* leftWindow = parent->DC.ChildWindows.back();
    ImGui::SameLine();
    renderEditor(m_right, "##sbs_right", 0.0f);
    ImGuiWindow* rightWindow = parent->DC.ChildWindows.back();
    ImGui::PopFont();
    // Keep both sides on the same lines: whichever side scrolled drives the other.
    float target = -1.0f;
    if (leftWindow->Scroll.y != m_syncedScroll)
        target = leftWindow->Scroll.y;
    else if (rightWindow->Scroll.y != m_syncedScroll)
        target = rightWindow->Scroll.y;
    if (target >= 0.0f) {
        ImGui::SetScrollY(leftWindow, target);
        ImGui::SetScrollY(rightWindow, target);
        m_syncedScroll = target;
    }
    ImGui::EndChild();
}

int DiffPanel::termSides() const
{
    if (!m_file)
        return 0;
    if (m_file->firstClass)
        return m_file->sides;
    if (m_selection.kind == SelKind::Commit)
        if (const ConflictList* c = m_session.conflictsOf(m_selection.id))
            for (const auto& [path, sides] : *c)
                if (path == m_file->path)
                    return sides;
    return 0;
}

std::string DiffPanel::languageName() const
{
    if (!m_file)
        return "None";
    const TextEditor::Language* l = languageFor(m_file->path);
    return l ? l->name : "None";
}

void DiffPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Diff, open)) {
        ImGui::End();
        return;
    }
    // Alt+Down / Alt+Up: next / previous hunk. A routed shortcut owns its key, so ImGui neither
    // moves the navigation cursor on the arrow nor toggles the menu layer when Alt is released.
    if (!ImGui::GetIO().WantTextInput) {
        if (hotkey(ImGuiMod_Alt | ImGuiKey_DownArrow, ImGuiInputFlags_RouteFocused | ImGuiInputFlags_Repeat))
            goToHunk(true);
        if (hotkey(ImGuiMod_Alt | ImGuiKey_UpArrow, ImGuiInputFlags_RouteFocused | ImGuiInputFlags_Repeat))
            goToHunk(false);
    }
    drawToolbar();
    if (m_file) {
        std::string title = m_file->oldPath.empty() ? m_file->path : m_file->oldPath + " " ICON_MS_ARROW_RIGHT_ALT " " + m_file->path;
        if (m_selection.kind == SelKind::Stash)
            title += "  [" + std::string(groupName(m_file->group)) + " part]";
        ImGui::TextUnformatted(title.c_str());
    }
    ImGui::Separator();
    if (!m_diff || m_diff->files.empty()) {
        if (m_file && !m_loading && m_diff && !m_diff->error.empty()) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme().palette().conflict);
            plainText((m_diff->error + "###diff_error").c_str());
            ImGui::PopStyleColor();
        } else if (m_file && !m_loading && m_file->group == FileGroup::Conflicted) {
            ImGui::PushStyleColor(ImGuiCol_Text, theme().palette().conflict);
            plainText(std::string(kConflictNote), "diff_conflict");
            ImGui::PopStyleColor();
        } else if (m_file && !m_loading) {
            ImGui::TextDisabled("No differences");
        }
        else if (!m_file)
            ImGui::TextDisabled("Select a file to see its changes");
        ImGui::End();
        return;
    }
    const core::DiffFile& f = m_diff->files.front();
    drawPlaceholder(f);
    if (m_file->group == FileGroup::Conflicted && !f.binary && !f.submodule && f.hunks.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, theme().palette().conflict);
        plainText(std::string(kConflictNote), "diff_conflict");
        ImGui::PopStyleColor();
        ImGui::End();
        return;
    }
    if (m_paletteTheme != static_cast<int>(theme().theme())) {
        m_paletteTheme = static_cast<int>(theme().theme());
        m_viewsDirty = true;
    }
    if (m_viewsDirty)
        buildViews();
    else
        buildShown();
    const bool canSideBySide = !f.binary && !f.submodule && f.oldText && f.newText;
    // The editors cut on Ctrl+X and Shift+Delete even though they are read-only (text would vanish): here a
    // cut is a copy. Taken before they render, so they no longer see the keys. Repeat keeps a held key
    // locked on its repeat frames too.
    const ImGuiInputFlags cutFlags = ImGuiInputFlags_RouteFocused | ImGuiInputFlags_Repeat;
    const bool cut = hotkey(ImGuiMod_Ctrl | ImGuiKey_X, cutFlags);
    m_cutKey = hotkey(ImGuiMod_Shift | ImGuiKey_Delete, cutFlags) || cut;
    if (!f.binary && !f.submodule) {
        if (m_session.app().settings().data().diffSideBySide && canSideBySide)
            drawSideBySide();
        else
            drawUnified();
        if (ImGui::BeginPopupEx(kMenuId, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar
                    | ImGuiWindowFlags_NoSavedSettings)) {
            drawMenuItems();
            ImGui::EndPopup();
        }
    }
    ImGui::End();
}

} // namespace ggui
