// Main menu, toolbar and global shortcuts (product spec §4.1; docs/spec/ui-spec.md §1).
#include "panels/HistoryPanel.hpp"
#include "panels/InfoPanel.hpp"
#include "platform/Platform.hpp"
#include "panels/CommitMenu.hpp"
#include "panels/RebasePanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "shell/Theme.hpp"
#include "shell/Widgets.hpp"
#include "util/Ui.hpp"

#include <IconsMaterialSymbols.h>
#include <imgui.h>
#include <cmath>
#include <algorithm>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

namespace ggui {

namespace fs = std::filesystem;

namespace {

// Width of the toolbar's repository switcher: it fits the name shown, from the least to the most, in font sizes.
constexpr float kRepoComboMinEm = 12.0f;
constexpr float kRepoComboMaxEm = 28.0f;
constexpr size_t kRecentListMaxRows = 12; // the Recent lists scroll past this many rows

// Commit that toolbar/menu commit actions apply to: the selected commit, else HEAD.
core::Oid targetCommit(Session& s)
{
    if (s.selection().kind == SelKind::Commit)
        return s.selection().id;
    return s.snapshot()->head;
}

bool textConflictsOnly(Session& s)
{
    const auto st = s.status();
    if (!st)
        return false;
    bool any = false;
    for (const auto& e : st->conflicted) {
        if (e.firstClass)
            continue;
        any = true;
        if (e.binary || !e.stage2 || !e.stage3)
            return false;
    }
    return any;
}

// Native (index) conflicts left in the working tree.
bool nativeConflicts(Session& s)
{
    const auto st = s.status();
    return st && std::any_of(st->conflicted.begin(), st->conflicted.end(), [](const auto& e) { return !e.firstClass; });
}

// Icon for a dockable panel's View-menu visibility toggle.
const char* panelIcon(const char* name)
{
    if (name == panel::History)
        return ICON_MS_HISTORY;
    if (name == panel::Changes)
        return ICON_MS_CHECKLIST;
    if (name == panel::Info)
        return ICON_MS_INFO;
    if (name == panel::Diff)
        return ICON_MS_DIFFERENCE;
    if (name == panel::Blame)
        return ICON_MS_PERSON_SEARCH;
    if (name == panel::Branches)
        return ICON_MS_FORK_RIGHT;
    if (name == panel::Tags)
        return ICON_MS_SELL;
    if (name == panel::Repositories)
        return ICON_MS_FOLDER; // the permanent repository list
    if (name == panel::Worktrees)
        return ICON_MS_FOLDER_COPY; // one checkout per folder
    if (name == panel::Remotes)
        return ICON_MS_CLOUD;
    if (name == panel::Stashes)
        return ICON_MS_INVENTORY_2;
    if (name == panel::Reflog)
        return ICON_MS_MANAGE_HISTORY;
    if (name == panel::Operations)
        return ICON_MS_BUILD;
    return ICON_MS_VISIBILITY;
}

} // namespace

void App::handleShortcuts()
{
    using namespace ImGui;
    const ImGuiInputFlags global = ImGuiInputFlags_RouteGlobal;
    if (Shortcut(ImGuiMod_Ctrl | ImGuiKey_O, global))
        pickAndOpenRepository();
    if (Shortcut(ImGuiMod_Ctrl | ImGuiKey_Q, global))
        requestQuit();
    if (!m_session || !m_session->opened())
        return;
    Session& s = *m_session;
    const bool free = s.actions().busy().empty() && !m_dialogs.anyOpen();
    if (Shortcut(ImGuiMod_Ctrl | ImGuiKey_W, global))
        post([this] { closeRepository(); });
    else if (Shortcut(ImGuiKey_F5, global))
        s.refresh();
    else if (Shortcut(ImGuiKey_F6, global))
        s.nextChangedFile(+1);
    else if (Shortcut(ImGuiMod_Shift | ImGuiKey_F6, global))
        s.nextChangedFile(-1);
    else if (Shortcut(ImGuiMod_Ctrl | ImGuiKey_N, global) && free && (!targetCommit(s).isNull() || s.snapshot()->headUnborn))
        s.newCommitOn(targetCommit(s));
    else if (Shortcut(ImGuiMod_Ctrl | ImGuiKey_Z, global) && free)
        s.actions().undo(false);
    else if (Shortcut(ImGuiMod_Ctrl | ImGuiKey_Y, global) && free)
        s.actions().undo(true);
}

// Ctrl+wheel anywhere changes the UI scale by 10 % a notch (GG-46). It runs at the end of the frame, after
// every window has been drawn: a window that wants Ctrl+wheel for itself takes the wheel with
// ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY) (or SetKeyOwner) while it is hovered or active, the same way
// ImGui's own scrolling asks for the wheel, and the wheel is then not ours.
void App::handleZoomWheel()
{
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.KeyCtrl || io.KeyShift || io.KeyAlt || io.MouseWheel == 0.0f)
        return;
    if (!ImGui::TestKeyOwner(ImGuiKey_MouseWheelY, ImGuiKeyOwner_NoOwner))
        return;
    // A touchpad sends fractions of a notch: they add up, and whole percents are applied.
    m_zoomWheel += io.MouseWheel;
    const int delta = static_cast<int>(std::lround(m_zoomWheel * 10.0f));
    if (delta == 0)
        return;
    m_zoomWheel -= static_cast<float>(delta) / 10.0f;
    SettingsData& d = m_settings.data();
    const int before = static_cast<int>(std::lround(d.uiScale * 100.0f));
    const int percent = std::clamp(before + delta, kUiScaleMinPercent, kUiScaleMaxPercent);
    if (percent == before)
        return;
    d.uiScale = static_cast<float>(percent) / 100.0f;
    applyTheme(); // only the style changes (FontScaleMain): no font reload, so it is safe mid-frame
    m_settings.save();
}

// A clean Alt tap (ImGui's own toggle: no other key, text or modifier in between) normally switches the
// focused window to its menu layer, which does nothing for a panel without a menu bar. Then the main menu
// bar takes the focus on its menu layer; leaving it (Escape or Alt again) hands focus back.
void App::handleMenuBarKey()
{
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ImGuiWindow* bar = ImGui::FindWindowByName("##MainMenuBar");
    if (!bar)
        return;
    const bool popupsClosed = m_menuPopups > 0 && g.OpenPopupStack.Size == 0;
    m_menuPopups = g.OpenPopupStack.Size;
    if (m_menuBarReturn != 0 && g.OpenPopupStack.Size == 0) {
        // Escape (or Alt) out of the bar's menu layer, or Escape out of its last menu (ImGui then focuses another window).
        const bool escape = ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        bool left = g.NavWindow == bar ? g.NavLayer == ImGuiNavLayer_Main : escape;
        // An item was activated: the menus closed and focus stayed on the bar or the dock host. An action that opened
        // a dialog or focused another window itself keeps that.
        // (The closed popup keeps the nav window for a frame, so this watches for a few frames.)
        if (popupsClosed && !escape)
            m_menuActivated = 3;
        if (m_menuActivated > 0) {
            --m_menuActivated;
            if (m_dialogs.anyOpen() || !g.NavWindow || ((g.NavWindow->Flags & ImGuiWindowFlags_Popup) == 0 && g.NavWindow != bar && !g.NavWindow->DockNodeAsHost))
                m_menuActivated = 0;
            else if (g.NavWindow == bar || g.NavWindow->DockNodeAsHost)
                left = true;
        }
        if (left)
            if (ImGuiWindow* back = ImGui::FindWindowByID(m_menuBarReturn))
                ImGui::FocusWindow(back);
        if (left || (g.NavWindow != bar && m_menuActivated == 0)) {
            m_menuBarReturn = 0;
            m_menuActivated = 0;
        }
        if (left)
            return;
    }
    // Alt+X, Alt+Space, Alt+arrows: ImGui's own cancel misses a key that arrives in the same frame as Alt.
    for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_ReservedForModCtrl && !m_altOtherKey; ++k)
        if ((k < ImGuiKey_LeftCtrl || k > ImGuiKey_RightSuper) && ImGui::IsKeyPressed(static_cast<ImGuiKey>(k), ImGuiInputFlags_None, ImGuiKeyOwner_Any))
            m_altOtherKey = true;
    const bool released = ImGui::IsKeyReleased(ImGuiKey_LeftAlt) || ImGui::IsKeyReleased(ImGuiKey_RightAlt);
    const bool altDown = ImGui::IsKeyDown(ImGuiKey_LeftAlt) || ImGui::IsKeyDown(ImGuiKey_RightAlt);
    const bool clean = !m_altOtherKey;
    if (!altDown)
        m_altOtherKey = false;
    const bool tapped = clean && released && m_navPrev.toggleLayer && m_navPrev.idle && !g.IO.KeyCtrl && !g.IO.KeyShift && !g.IO.KeySuper;
    if (!tapped || !g.NavWindow || g.NavWindow == bar || m_navPrev.layer != ImGuiNavLayer_Main || g.OpenPopupStack.Size > 0 || m_dialogs.anyOpen())
        return;
    // ImGui did nothing (the window has no menu layer) or moved to the dock host's tab bars: the menu bar is what Alt is for.
    const bool unchanged = g.NavLayer == ImGuiNavLayer_Main && g.NavWindow->ID == m_navPrev.window;
    const bool tabBars = g.NavLayer == ImGuiNavLayer_Menu && g.NavWindow->DockNodeAsHost != nullptr;
    if (!unchanged && !tabBars)
        return;
    m_menuBarReturn = m_navPrev.window;
    ImGui::FocusWindow(bar);
    bar->NavLastIds[ImGuiNavLayer_Menu] = 0;
    g.NavLayer = ImGuiNavLayer_Menu; // the first menu
    ImGui::NavInitWindow(bar, true);
    ImGui::SetNavCursorVisibleAfterMove();
}

// Called at the end of a frame: what the next frame's Alt release acts on.
void App::snapshotNavToggle()
{
    ImGuiContext& g = *ImGui::GetCurrentContext();
    m_navPrev.toggleLayer = g.NavWindowingToggleLayer;
    m_navPrev.idle = g.ActiveId == 0 || g.ActiveIdAllowOverlap;
    m_navPrev.window = g.NavWindow ? g.NavWindow->ID : 0;
    m_navPrev.layer = g.NavLayer;
}

const core::RepoSummary* App::repoSummary(const fs::path& path) const
{
    if (m_liveValid && m_liveSummary.path == path)
        return &m_liveSummary;
    const auto it = m_summaryIndex.find(path);
    return it == m_summaryIndex.end() ? nullptr : it->second;
}

const core::RepoSummary* App::recentInfo(size_t i) const
{
    const auto& recent = m_settings.data().recent;
    return i < recent.size() ? repoSummary(fs::path(recent[i])) : nullptr;
}

std::vector<const core::RepoSummary*> App::recentInfos() const
{
    const auto& recent = m_settings.data().recent;
    std::vector<const core::RepoSummary*> infos(recent.size(), nullptr);
    for (size_t i = 0; i < recent.size(); ++i)
        infos[i] = repoSummary(fs::path(recent[i]));
    return infos;
}

std::string App::recentDetail(const core::RepoSummary* info, bool& elided) const
{
    elided = false;
    if (!info)
        return {};
    const std::string detail = summaryText(*info, m_settings.data().historyBadgePrefix, m_settings.data().historyBadgeSuffix);
    elided = detail != summaryText(*info);
    return detail;
}

std::string App::recentMenuText(size_t i) const
{
    const auto& recent = m_settings.data().recent;
    if (i >= recent.size())
        return {};
    bool elided = false;
    const std::string detail = recentDetail(recentInfo(i), elided);
    return summaryWarnPrefix(recentInfo(i)) + uniqueRecentNames(recent)[i].text() + (detail.empty() ? std::string() : "  " + detail);
}

void App::drawRecentMenu()
{
    // A menu item acts when the mouse button is released on it (also after a press on "Repository").
    drawRecentList("##recent_filter", "recent_menu_", 0.0f, false, ImGuiSelectableFlags_SelectOnRelease | ImGuiSelectableFlags_SetNavIdOnHover);
}

// The Recent submenu and the toolbar switcher: the filter field and one row for each recent repository (the
// name, then its branch and upstream, dimmed). The field is as wide as the longest row of all, so the list keeps
// its width while the user types. `minWidth` is the least width of a row (the combo's own width in the switcher);
// `focusRow` makes the current row (else the first) the one a popup opened by keyboard starts on, not the field.
// Past `kRecentListMaxRows` recent repositories the rows scroll in a child window, so the field stays in view; the
// item IDs are those of the popup window. A shorter list has no child: the nav window stays the menu, so Left and
// Right reach the menu bar as they do on menu items.
void App::drawRecentList(const char* filterId, const char* idPrefix, float minWidth, bool focusRow, int rowFlags)
{
    // The filter belongs to one opening of a list: the other place does not inherit it.
    if (ImGui::IsWindowAppearing())
        m_recentFilter.text.clear();
    const auto& recent = m_settings.data().recent;
    const auto names = uniqueRecentNames(recent);
    const auto infos = recentInfos();
    const std::string currentKey = currentRepoKey();
    struct Row {
        size_t index;
        std::string text; // the warning icon (if any), the name, two spaces and the detail
        size_t warnLength; // the length of the warning icon and its space (0 when the row has none)
        size_t nameLength; // the end of the name in `text`
        const core::RepoSummary* info;
        bool elided;
    };
    std::vector<Row> rows;
    float widest = 0.0f;
    for (size_t i : recentDisplayOrder(recent, m_settings.data().recentOrder)) {
        Row row{i, std::string(), 0, 0, infos[i], false};
        const std::string warnPrefix = summaryWarnPrefix(row.info);
        row.text = warnPrefix + names[i].text();
        row.warnLength = warnPrefix.size();
        row.nameLength = row.text.size();
        const std::string detail = recentDetail(row.info, row.elided);
        if (!detail.empty())
            row.text += "  " + detail;
        widest = std::max(widest, ImGui::CalcTextSize(row.text.c_str()).x);
        rows.push_back(std::move(row));
    }
    // Past the row limit the child has a scrollbar, which takes its width from the rows.
    const bool scrollArea = rows.size() > kRecentListMaxRows; // all rows, not the visible ones: the layout holds while the user types
    const float bar = scrollArea ? ImGui::GetStyle().ScrollbarSize : 0.0f;
    const float width = std::max({ImGui::GetFontSize() * 16, minWidth, widest + bar});
    ImGui::SetNextItemWidth(width);
    ImGui::InputTextWithHint(filterId, "Filter", &m_recentFilter.text);
    if (itemHoveredForTooltip())
        tooltip("Comma separates terms. All terms must match. A leading - excludes a term. Use \\ before , or - to match it as text.");
    const FilterExpr& recentFilter = m_recentFilter.expr();

    std::vector<const Row*> visible;
    for (const Row& row : rows)
        if (recentFilter.matches({recent[row.index], names[row.index].text()}))
            visible.push_back(&row);
    const bool hasCurrent = std::any_of(visible.begin(), visible.end(), [&](const Row* r) { return recent[r->index] == currentKey; });
    std::string forget;
    if (!visible.empty()) {
        const ImGuiID popupId = ImGui::GetCurrentWindow()->ID;
        if (scrollArea) {
            const float height = static_cast<float>(std::min(visible.size(), kRecentListMaxRows)) * ImGui::GetTextLineHeightWithSpacing();
            ImGui::BeginChild("##recent_rows", ImVec2(width, height), ImGuiChildFlags_NavFlattened, ImGuiWindowFlags_NoBackground);
            // Each opening starts at the top. A list that starts on its current row keeps its scroll: SetScrollY() would
            // move the list away from the row that SetItemDefaultFocus() scrolls to or leaves in view.
            if (ImGui::IsWindowAppearing() && !(focusRow && hasCurrent))
                ImGui::SetScrollY(0.0f);
            ImGui::PushOverrideID(popupId); // the rows keep the IDs they would have in the popup itself
        }
        for (const Row* row : visible) {
            const std::string& path = recent[row->index];
            const bool current = path == currentKey;
            const std::string id = idPrefix + std::to_string(row->index);
            // The child is not a popup: the click closes the popup here, not in Selectable(). In the menu, Selectable()
            // closes the whole menu chain.
            const auto selectFlags = static_cast<ImGuiSelectableFlags>(rowFlags) | (scrollArea ? ImGuiSelectableFlags_NoAutoClosePopups : 0);
            const size_t prefixEnd = row->warnLength + names[row->index].prefix.size();
            if (selectableTextDimRanges(row->text, id, {{row->warnLength, prefixEnd}, {row->nameLength, row->text.size()}}, current,
                    selectFlags, ImVec2(0, 0), row->warnLength, summaryWarnColor())) {
                if (!current)
                    post([this, path] { openRepository(path); });
                if (scrollArea)
                    ImGui::CloseCurrentPopup();
            }
            if (focusRow && (current || (!hasCurrent && row == visible.front())))
                ImGui::SetItemDefaultFocus();
            if (itemHoveredForTooltip()) {
                std::string text = path;
                if (row->warnLength)
                    text += "\n" + summaryWarningText(*row->info);
                if (row->elided)
                    text += summaryNamesText(*row->info);
                if (!current)
                    text += "\nDel removes";
                tooltip("%s", text.c_str());
            }
            if (!current && (hoveredDeletePressed() || (ImGui::IsItemFocused() && ImGui::IsKeyPressed(ImGuiKey_Delete, false))))
                forget = path;
        }
        if (scrollArea) {
            ImGui::NavMoveRequestTryWrapping(ImGui::GetCurrentWindow(), ImGuiNavMoveFlags_LoopY); // the child is the nav window
            ImGui::PopID();
            const ImGuiWindow* rowsWindow = ImGui::GetCurrentWindow();
            ImGui::EndChild();
            // In the menu the menu bar moves to the next top menu on Right only when the nav window is a menu: the child is
            // not, so the nav window is the menu while the move request has no result.
            ImGuiContext& imgui = *ImGui::GetCurrentContext();
            ImGuiWindow* menu = ImGui::GetCurrentWindow();
            if ((menu->Flags & ImGuiWindowFlags_ChildMenu) && imgui.NavWindow == rowsWindow && imgui.NavMoveDir == ImGuiDir_Right
                && ImGui::NavMoveRequestButNoResultYet())
                imgui.NavWindow = menu;
        }
    }
    if (!forget.empty())
        m_settings.forgetRecent(forget);
    if (visible.empty())
        ImGui::TextDisabled(recent.empty() ? "No recent repositories" : "No match");
}

void App::drawMenuBar()
{
    if (!ImGui::BeginMainMenuBar())
        return;
    Session* s = (m_session && m_session->opened()) ? m_session.get() : nullptr;
    const bool free = s && s->actions().busy().empty();
    if (ImGui::BeginMenu("Repository")) {
        if (menuItem(ICON_MS_FOLDER_OPEN, "Open...", "Ctrl+O"))
            pickAndOpenRepository();
        if (menuItem(ICON_MS_CREATE_NEW_FOLDER, "Initialize..."))
            initializeRepository();
        if (menuItem(ICON_MS_CLOUD_DOWNLOAD, "Clone..."))
            showCloneDialog();
        if (beginMenu(ICON_MS_HISTORY, "Recent")) {
            drawRecentMenu();
            ImGui::EndMenu();
        }
        ImGui::Separator();
        if (menuItem(ICON_MS_OPEN_IN_NEW, "Open working directory", nullptr, false, s && !s->snapshot()->bare))
            openInFileManager(s->snapshot()->workdir);
        if (menuItem(ICON_MS_CONTENT_COPY, "Copy path", nullptr, false, s != nullptr))
            ImGui::SetClipboardText(s->path().string().c_str());
        if (menuItem(ICON_MS_CLOSE, "Close repository", "Ctrl+W", false, s != nullptr))
            post([this] { closeRepository(); });
        if (menuItem(ICON_MS_REFRESH, "Refresh", "F5", false, s != nullptr))
            s->refresh();
        ImGui::Separator();
        if (menuItem(ICON_MS_DOWNLOAD, "Fetch", nullptr, false, free))
            s->actions().fetch("", false, false);
        if (menuItem(ICON_MS_DOWNLOAD, "Fetch more...", nullptr, false, free && !s->snapshot()->remotes.empty()))
            s->showFetchMoreDialog("");
        if (menuItem(ICON_MS_DELETE_SWEEP, "Forget local...", nullptr, false, free && !s->snapshot()->remotes.empty()))
            s->showForgetDialog("");
        std::string reason;
        if (menuItem(ICON_MS_ARROW_DOWNWARD, "Pull", nullptr, false, free && s->pullAvailable(&reason)))
            s->actions().pull(PullMode::Config);
        if (menuItem(ICON_MS_UPLOAD, "Push", nullptr, false, free && !s->snapshot()->headDetached))
            s->pushCurrent();
        ImGui::Separator();
        if (menuItem(ICON_MS_SETTINGS, "Settings..."))
            openSettings();
        if (menuItem(ICON_MS_LOGOUT, "Quit", "Ctrl+Q"))
            requestQuit();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Commit")) {
        const core::Oid at = s ? targetCommit(*s) : core::Oid{};
        if (menuItem(ICON_MS_ADD, "New commit", "Ctrl+N", false, free && (!at.isNull() || s->snapshot()->headUnborn)))
            s->newCommitOn(at);
        if (menuItem(ICON_MS_CHECK, "Commit...", nullptr, false, free && !s->snapshot()->bare))
            s->showCommitDialog();
        // The selected commit's history editing actions.
        const core::HistoryRow* selected = s && s->selection().kind == SelKind::Commit ? s->history().row(s->selection().id) : nullptr;
        ImGui::Separator();
        if (beginMenu(ICON_MS_LIST_ALT, "Selected commit", selected != nullptr)) {
            drawCommitIntegrateItems(*s, *selected);
            ImGui::Separator();
            drawCommitPickItems(*s, *selected);
            ImGui::Separator();
            drawCommitEditItems(*s, *selected);
            ImGui::EndMenu();
        }
        if (menuItem(ICON_MS_LOW_PRIORITY, "Interactive rebase...", nullptr, false, free && !s->snapshot()->headUnborn))
            showInteractiveRebaseDialog(*s, "HEAD");
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
        if (menuItem(ICON_MS_UNDO, "Undo", "Ctrl+Z", false, free))
            s->actions().undo(false);
        if (menuItem(ICON_MS_REDO, "Redo", "Ctrl+Y", false, free))
            s->actions().undo(true);
        ImGui::Separator();
        if (menuItem(ICON_MS_CONTENT_PASTE, "Apply patch...", nullptr, false, free))
            s->showApplyPatchDialog();
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        auto& panels = m_settings.data().panels;
        for (const char* name : panel::All) {
            bool visible = panels.count(name) ? panels[name] : panel::defaultVisible(name);
            if (menuItem(panelIcon(name), name, nullptr, &visible, s != nullptr)) {
                panels[name] = visible;
                m_settings.save();
            }
        }
        ImGui::Separator();
        if (menuItem(ICON_MS_NAVIGATE_BEFORE, "Previous changed file", "Shift+F6", false, s != nullptr))
            s->nextChangedFile(-1);
        if (menuItem(ICON_MS_NAVIGATE_NEXT, "Next changed file", "F6", false, s != nullptr))
            s->nextChangedFile(+1);
        ImGui::Separator();
        if (menuItem(ICON_MS_GRID_VIEW, "Reset layout"))
            resetLayout();
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

void App::drawRepositoryButtons()
{
    Session* s = (m_session && m_session->opened()) ? m_session.get() : nullptr;
    const std::string busy = s ? s->actions().busyTooltip() : std::string();
    const bool free = s && busy.empty();
    auto tip = [&](const char* normal) { return busy.empty() ? normal : busy.c_str(); };

    // New / Commit / Undo / Redo
    const bool canNew = s && (!targetCommit(*s).isNull() || s->snapshot()->headUnborn);
    if (iconButton(ICON_MS_ADD, "##tb_new", tip("New commit on the selection, checked out detached (Ctrl+N)"), free && canNew))
        s->newCommitOn(targetCommit(*s));
    ImGui::SameLine();
    const bool shift = ImGui::GetIO().KeyShift;
    bool canSquash = false;
    if (free && !s->snapshot()->head.isNull() && s->snapshot()->state == core::RepoState::None) {
        const auto st = s->status();
        canSquash = st && !st->partial && !nativeConflicts(*s)
            && (!st->staged.empty() || !st->unstaged.empty() || (shift && !st->untracked.empty()));
    }
    if (iconButton(ICON_MS_EDIT_NOTE, "##tb_squash",
            tip("Squash the changes into HEAD: the staged ones, else all modified (Shift: also the untracked files)"),
            canSquash))
        s->actions().squashIntoHead(shift);
    ImGui::SameLine();
    if (iconButton(ICON_MS_CHECK " Commit", "##tb_commit", tip("Commit the index (tick Amend to rewrite HEAD)"),
            free && !s->snapshot()->bare))
        s->showCommitDialog();
    ImGui::SameLine();
    if (iconButton(ICON_MS_UNDO, "##tb_undo", tip("Undo (Ctrl+Z)"), free, ImDrawFlags_RoundCornersLeft))
        s->actions().undo(false);
    ImGui::SameLine(0, 0);
    if (iconButton(ICON_MS_REDO, "##tb_redo", tip("Redo (Ctrl+Y)"), free, ImDrawFlags_RoundCornersRight))
        s->actions().undo(true);
    ImGui::SameLine();
    if (iconButton(ICON_MS_REFRESH, "##tb_refresh", "Refresh (F5)", s != nullptr))
        s->refresh();

    // Fetch / Pull / Push
    ImGui::SameLine();
    const bool hasRemotes = s && !s->snapshot()->remotes.empty();
    if (iconButton(ICON_MS_DOWNLOAD " Fetch", "##tb_fetch", tip("Fetch all remotes"), free && hasRemotes, ImDrawFlags_RoundCornersLeft))
        s->actions().fetch("", false, false);
    ImGui::SameLine(0, 0);
    if (iconButton(ICON_MS_EXPAND_MORE, "##tb_fetch_menu", tip("Fetch options"), free && hasRemotes, ImDrawFlags_RoundCornersRight))
        ImGui::OpenPopup("##fetch_menu");
    if (ImGui::BeginPopup("##fetch_menu")) {
        for (const auto& r : s->snapshot()->remotes)
            if (menuItem(ICON_MS_DOWNLOAD, ("Fetch " + r.name).c_str()))
                s->actions().fetch(r.name, false, false);
        ImGui::Separator();
        if (menuItem(ICON_MS_DELETE_SWEEP, "Fetch and prune"))
            s->actions().fetch("", true, false);
        if (menuItem(ICON_MS_SELL, "Fetch tags"))
            s->actions().fetch("", false, true);
        if (menuItem(ICON_MS_DOWNLOAD, "Fetch more..."))
            s->showFetchMoreDialog("");
        if (menuItem(ICON_MS_DELETE_SWEEP, "Forget local..."))
            s->showForgetDialog("");
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    std::string pullReason;
    const bool canPull = s && s->pullAvailable(&pullReason);
    const int incoming = s ? s->incoming() : 0;
    const std::string pullLabel = std::string(ICON_MS_ARROW_DOWNWARD) + " Pull" + (incoming ? " " ICON_MS_ARROW_DOWNWARD_ALT + core::countText(incoming) : "");
    if (iconButton(pullLabel.c_str(), "##tb_pull", !busy.empty() ? busy.c_str() : canPull ? "Pull from the upstream" : pullReason.c_str(),
            free && canPull, ImDrawFlags_RoundCornersLeft))
        s->actions().pull(PullMode::Config);
    ImGui::SameLine(0, 0);
    if (iconButton(ICON_MS_EXPAND_MORE, "##tb_pull_menu", tip("Pull options"), free && canPull, ImDrawFlags_RoundCornersRight))
        ImGui::OpenPopup("##pull_menu");
    if (ImGui::BeginPopup("##pull_menu")) {
        if (menuItem(ICON_MS_MERGE, "Pull (merge)"))
            s->actions().pull(PullMode::Merge);
        if (menuItem(ICON_MS_LOW_PRIORITY, "Pull (rebase)"))
            s->actions().pull(PullMode::Rebase);
        if (menuItem(ICON_MS_FAST_FORWARD, "Pull (fast-forward only)"))
            s->actions().pull(PullMode::FastForwardOnly);
        ImGui::EndPopup();
    }
    ImGui::SameLine();
    const bool canPush = s && !s->snapshot()->headDetached && !s->snapshot()->headUnborn && hasRemotes;
    const int outgoing = s ? s->outgoing() : 0;
    const std::string pushLabel = std::string(ICON_MS_UPLOAD) + " Push" + (outgoing ? " " ICON_MS_ARROW_UPWARD_ALT + core::countText(outgoing) : "");
    const auto* curBranch = s ? s->snapshot()->currentBranch() : nullptr;
    const bool localUp = curBranch && curBranch->upstreamLocal;
    if (iconButton(pushLabel.c_str(), "##tb_push", localUp ? "The upstream is a local branch" : tip("Push the current branch"),
            free && canPush && !localUp, ImDrawFlags_RoundCornersLeft))
        s->pushCurrent();
    ImGui::SameLine(0, 0);
    if (iconButton(ICON_MS_EXPAND_MORE, "##tb_push_menu", tip("Push options"), free && hasRemotes, ImDrawFlags_RoundCornersRight))
        ImGui::OpenPopup("##push_menu");
    if (ImGui::BeginPopup("##push_menu")) {
        if (menuItem(ICON_MS_UPLOAD, "Push to...", nullptr, false, canPush))
            s->showPushToDialog();
        if (menuItem(ICON_MS_WARNING, "Force with lease...", nullptr, false, canPush && !localUp)) {
            const auto* b = s->snapshot()->currentBranch();
            if (b && !b->remoteBranchPart().empty()) {
                Form f;
                f.title = "Force push";
                f.message = "Overwrite " + b->upstream + " with " + b->name + " (--force-with-lease)?";
                const std::string remote = b->upstreamRemote, rb = b->remoteBranchPart(), local = b->name;
                const std::string lease = s->actions().trackingOid(remote, rb);
                f.buttons.push_back({"Force push", [s, remote, local, rb, lease](Form&) { s->actions().push(remote, local, rb, false, true, false, {}, lease); }});
                f.buttons.back().danger = true;
                f.buttons.push_back({"Cancel", {}});
                m_dialogs.open(std::move(f));
            } else {
                s->showPushToDialog();
            }
        }
        if (menuItem(ICON_MS_SELL, "Push tags")) {
            const auto* b = s->snapshot()->currentBranch();
            std::string remote = s->snapshot()->remotes.front().name;
            if (b && !b->upstreamRemote.empty())
                remote = b->upstreamRemote;
            s->actions().push(remote, "", "", false, false, true);
        }
        ImGui::EndPopup();
    }
    // Stash / Pop
    ImGui::SameLine();
    const bool dirty = s && s->status() && !s->status()->empty();
    if (iconButton(ICON_MS_ARROW_CIRCLE_DOWN, "##tb_stash", tip("Stash changes..."), free && dirty, ImDrawFlags_RoundCornersLeft))
        s->showStashDialog();
    ImGui::SameLine(0, 0);
    if (iconButton(ICON_MS_ARROW_CIRCLE_UP, "##tb_pop", tip("Pop the latest stash"), free && !s->snapshot()->stashes.empty(),
            ImDrawFlags_RoundCornersRight))
        s->popStash();
}

void App::drawEditBanner()
{
    // An Edit commit session (§4.3): amending HEAD restacks what comes after it.
    Session& s = *m_session;
    const auto& edit = s.editSession();
    if (!edit)
        return;
    ImGui::SameLine();
    const std::string text = "Editing " + edit->commit.substr(0, s.shortIdLength()) + " of " + edit->branch
        + " \xe2\x80\x94 amend to restack " + std::to_string(edit->descendants) + " descendant"
        + (edit->descendants == 1 ? "" : "s");
    drawBadge((text + "###tb_edit").c_str(), theme().palette().conflictFill);
    const std::string branch = edit->branch;
    ImGui::BeginDisabled(!s.actions().busy().empty());
    ImGui::SameLine();
    if (smallButton(ICON_MS_KEYBOARD_RETURN, ("Return to " + branch + "##tb_edit_return").c_str()))
        s.actions().checkout(branch, false);
    ImGui::SameLine();
    if (smallButton(ICON_MS_CLOSE, "Stop editing##tb_edit_stop"))
        s.stopEditing();
    ImGui::EndDisabled();
}

void App::drawStateBadge()
{
    Session& s = *m_session;
    const auto& snap = *s.snapshot();
    if (snap.state == core::RepoState::None) {
        const auto st = s.status();
        if (!st || st->headConflicts.empty())
            return;
        // Not resolved: still conflicted, or an edit broke a region and left markers as text.
        size_t unresolved = 0;
        for (const auto& path : st->headConflicts) {
            auto broken = [&](const auto& e) { return e.path == path && !e.brokenMarkerLines.empty(); };
            if (std::any_of(st->conflicted.begin(), st->conflicted.end(), [&](const auto& e) { return e.path == path; })
                || std::any_of(st->staged.begin(), st->staged.end(), broken)
                || std::any_of(st->unstaged.begin(), st->unstaged.end(), broken))
                ++unresolved;
        }
        ImGui::SameLine();
        drawBadge("CONFLICTED COMMIT###tb_head_conflict", theme().palette().conflictFill);
        ImGui::SameLine();
        ImGui::BeginDisabled(!s.actions().busy().empty() || unresolved > 0 || nativeConflicts(s));
        if (smallButton(ICON_MS_CHECK_CIRCLE, "Amend resolution##tb_amend_resolution"))
            s.actions().amendResolution();
        if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (unresolved > 0)
                tooltip("HEAD has %zu unresolved conflicted file(s): resolve them, then amend HEAD", unresolved);
            else
                tooltip("Amend HEAD with the staged changes and the resolved files");
        }
        ImGui::EndDisabled();
        return;
    }
    ImGui::SameLine();
    std::string badge = core::repoStateBadge(snap.state);
    if (!snap.stateDetail.empty())
        badge += " " + snap.stateDetail;
    drawBadge((badge + "###tb_state").c_str(), theme().palette().conflictFill);
    // While git waits for the todo list (ggui as sequence.editor) the rebase has not started yet.
    const bool free = s.actions().busy().empty() && !editingForGit();
    if (editingForGit() && itemHoveredForTooltip())
        tooltip("git rebase -i waits for the list in the todo editor: Save or Cancel it first");
    ImGui::BeginDisabled(!free);
    const bool bisect = snap.state == core::RepoState::Bisecting;
    ImGui::SameLine();
    if (!bisect && smallButton(ICON_MS_PLAY_ARROW, "Continue##tb_continue"))
        s.actions().continueOperation();
    if (!bisect)
        ImGui::SameLine();
    const bool canSkip = snap.state != core::RepoState::Merging;
    if (canSkip && smallButton(ICON_MS_SKIP_NEXT, "Skip##tb_skip"))
        s.actions().skipOperation();
    if (canSkip)
        ImGui::SameLine();
    if (smallButton(bisect ? ICON_MS_RESTART_ALT : ICON_MS_CANCEL, (bisect ? "Reset##tb_abort" : "Abort##tb_abort")))
        s.actions().abortOperation();
    if (textConflictsOnly(s)) {
        ImGui::SameLine();
        if (smallButton(ICON_MS_CHECK_CIRCLE, "Commit with conflicts##tb_commit_conflicts"))
            s.actions().commitWithConflicts();
        if (itemHoveredForTooltip())
            tooltip("Record the text conflicts as first-class conflicts in the commit and finish the %s",
                core::repoStateBadge(snap.state));
    }
    if (snap.rebase) {
        // A stopped interactive rebase (§4.10 native, §4.13): amend, edit the rest, see where it is.
        if (!nativeConflicts(s)) {
            ImGui::SameLine();
            if (smallButton(ICON_MS_EDIT_NOTE, "Amend and continue##tb_amend_continue"))
                s.actions().amendAndContinue();
            if (itemHoveredForTooltip())
                tooltip("Amend HEAD with the staged changes (git commit --amend), then continue the rebase");
        }
        ImGui::SameLine();
        if (smallButton(ICON_MS_LIST_ALT, "Edit remaining todo##tb_edit_todo")) {
            RebasePanel::Request r;
            r.remaining = true;
            s.rebase().open(std::move(r));
        }
    }
    ImGui::EndDisabled();
    if (snap.rebase) {
        ImGui::SameLine();
        if (smallButton(ICON_MS_PENDING_ACTIONS, "Progress##tb_rebase_progress"))
            ImGui::OpenPopup("##rebase_progress");
        if (ImGui::BeginPopup("##rebase_progress")) {
            drawRebaseProgress(s, *snap.rebase);
            ImGui::EndPopup();
        }
    }
}

void App::drawRebaseProgress(Session& s, const core::RebaseProgress& rebase)
{
    const Palette& p = theme().palette();
    auto line = [&](const core::RebaseStep& step) {
        std::string text = step.action;
        if (!step.commit.empty())
            text += " " + step.commit.substr(0, s.shortIdLength());
        if (!step.text.empty())
            text += " " + step.text;
        return text;
    };
    const std::string branch = rebase.headName.rfind("refs/heads/", 0) == 0 ? rebase.headName.substr(11) : "detached HEAD";
    const size_t done = rebase.done.empty() ? 0 : rebase.done.size() - 1;
    plainText(("Rebasing " + branch + ": " + std::to_string(done) + " done, " + std::to_string(rebase.remaining.size())
                  + " remaining###rp_title").c_str());
    ImGui::SeparatorText("Done");
    for (size_t i = 0; i < done; ++i)
        ImGui::TextDisabled("%s", line(rebase.done[i]).c_str());
    if (done == 0)
        ImGui::TextDisabled("(nothing yet)");
    ImGui::SeparatorText("Stopped at");
    if (!rebase.done.empty()) {
        const core::RebaseStep& current = rebase.done.back();
        ImGui::PushStyleColor(ImGuiCol_Text, p.conflict);
        plainText((line(current) + "###rp_current").c_str());
        ImGui::PopStyleColor();
        std::string reason;
        if (nativeConflicts(s))
            reason = "Conflicts: resolve them (or Commit with conflicts), then Continue.";
        else if (current.action == "edit")
            reason = "Edit: change the commit (Amend and continue), or Continue as it is.";
        else if (current.action == "break")
            reason = "Break: Continue when you are ready.";
        else if (current.action == "exec")
            reason = "The command failed: fix the problem, then Continue.";
        else
            reason = "Continue to go on (or Skip this commit).";
        plainText((reason + "###rp_reason").c_str());
    }
    ImGui::SeparatorText("Remaining");
    for (size_t i = 0; i < rebase.remaining.size(); ++i)
        plainText((line(rebase.remaining[i]) + "###rp_next_" + std::to_string(i)).c_str());
    if (rebase.remaining.empty())
        ImGui::TextDisabled("(nothing: Continue finishes the rebase)");
}

void App::drawToolbar()
{
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(ImVec2(vp->WorkSize.x, 0));
    ImGui::SetNextWindowViewport(vp->ID);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoDocking
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoBringToFrontOnFocus;
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    // Named for the window navigator (Ctrl+Tab); "###" keeps the ID free of the title.
    ImGui::Begin("Toolbar###Toolbar", nullptr, flags);
    ImGui::PopStyleVar(2);
    const bool open = m_session && m_session->opened();

    drawRepositoryButtons();
    ImGui::SameLine();

    // Repository switcher (open + recent)
    const auto& recent = m_settings.data().recent;
    const auto names = uniqueRecentNames(recent);
    const std::string currentKey = currentRepoKey();
    std::string current = m_session ? m_session->displayName() : std::string("No repository");
    for (size_t i = 0; i < recent.size(); ++i)
        if (!currentKey.empty() && recent[i] == currentKey)
            current = names[i].text();
    // The width fits the name (text, padding, arrow); a longer one loses its start, so its end stays.
    const ImGuiStyle& style = ImGui::GetStyle();
    const float chrome = style.FramePadding.x * 2 + ImGui::GetFrameHeight();
    const float fontSize = ImGui::GetFontSize();
    const std::string shown = elideStart(current, fontSize * kRepoComboMaxEm - chrome);
    const float comboWidth = std::max(fontSize * kRepoComboMinEm, ImGui::CalcTextSize(shown.c_str()).x + chrome);
    ImGui::SetNextItemWidth(comboWidth);
    const bool popup = ImGui::BeginCombo("##tb_repo", shown.c_str(), ImGuiComboFlags_HeightLarge); // the list scrolls inside, not the popup
    if (!popup && shown != current && itemHoveredForTooltip())
        tooltip("%s", current.c_str());
    if (popup) {
        // The popup is at least as wide as the combo: the field fills the content width.
        drawRecentList("##tb_repo_filter", "switch_", comboWidth - style.WindowPadding.x * 2, true, 0);
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (iconButton(ICON_MS_FOLDER_OPEN, "##tb_open", "Open the working directory", open && !m_session->snapshot()->bare))
        openInFileManager(m_session->snapshot()->workdir);

    if (open) {
        const auto& snap = *m_session->snapshot();
        ImGui::SameLine();
        const std::string branch = snap.headDetached ? std::string("detached") : snap.headBranch;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(ICON_MS_CALL_SPLIT);
        ImGui::SameLine(0, 2);
        plainText((branch + "###tb_branch").c_str());
        ImGui::SameLine();
        const std::string headText = snap.head.isNull() ? std::string("(no commit)") : m_session->shortId(snap.head);
        if (snap.head.isNull())
            plainText((headText + "###tb_head").c_str());
        else
            commitId(snap.head.hex(), "tb_head");
        drawStateBadge();
        drawEditBanner();
    }

    // Activity spinner + Cancel
    std::vector<core::Activity> activities;
    if (m_session)
        activities = m_session->activities();
    for (auto& s : m_closing)
        if (s->opening())
            for (auto& a : s->activities())
                activities.push_back(a);
    const auto now = std::chrono::steady_clock::now();
    std::erase_if(activities, [&](const core::Activity& a) { return now - a.started < std::chrono::milliseconds(200); });
    if (!activities.empty()) {
        ImGui::SameLine();
        spinner("##tb_activity", ImGui::GetFontSize() * 0.45f);
        if (itemHoveredForTooltip() && beginTooltip()) {
            for (const auto& a : activities) {
                if (a.percent >= 0)
                    tooltipText(a.label + " (" + std::to_string(a.percent) + "%)");
                else
                    tooltipText(a.label);
            }
            ImGui::EndTooltip();
        }
        ImGui::SameLine();
        const auto& first = activities.front();
        if (first.percent >= 0)
            ImGui::Text("%s %d%%", first.label.c_str(), first.percent);
        else
            ImGui::TextUnformatted(first.label.c_str());
        ImGui::SameLine();
        if (smallButton(ICON_MS_CANCEL, "Cancel##tb_cancel") && m_session)
            m_session->cancelAll();
    }
    ImGui::End();
}

void App::pumpSequenceEditor()
{
    Session* s = (m_session && m_session->opened()) ? m_session.get() : nullptr;
    const std::string gitDir = s ? s->snapshot()->gitDir.string() : std::string();
    m_sequenceEditor.setRepository(gitDir);
    // Another ggui was started for this repository: show this window.
    if (m_sequenceEditor.takeRaise()) {
        m_platform.raise();
        m_platform.attention();
    }
    // The claim of an open that is over (opened: the session names the repository; failed: nothing).
    if (!m_claimedGitDir.empty() && m_pendingOpens == 0 && !(m_session && m_session->opening())) {
        m_sequenceEditor.claim({});
        m_claimedGitDir.clear();
    }
    if (m_sequenceOpen != 0 && !m_sequenceEditor.waiting(m_sequenceOpen)) {
        // git-gg went away (the rebase was interrupted in its terminal).
        m_sequenceOpen = 0;
        if (s && s->rebase().editingForGit()) {
            s->rebase().close();
            notify(Notice::Warning, "git rebase -i stopped waiting",
                "git no longer waits for the todo list (interrupted in its terminal); nothing was handed over.");
        }
    }
    const auto request = m_sequenceEditor.pending();
    if (!request)
        return;
    if (!s || request->gitDir != gitDir) {
        m_sequenceEditor.cancel(request->id); // the repository closed meanwhile
        return;
    }
    RebasePanel& panel = s->rebase();
    if (panel.isOpen()) {
        if (m_sequenceNoticed != request->id) {
            m_sequenceNoticed = request->id;
            notify(Notice::Info, "git rebase -i is waiting",
                "git rebase -i waits for the todo editor: Start or Cancel the open todo to see git's list.");
        }
        return;
    }
    const std::uint64_t id = request->id;
    m_sequenceEditor.shown(id);
    m_sequenceOpen = id;
    RebasePanel::Request r;
    RebasePanel::Request::Sequence sequence;
    sequence.context = request->context;
    sequence.remaining = request->remaining;
    sequence.done = [this, id](std::optional<std::string> text) {
        if (text)
            m_sequenceEditor.save(id, *text);
        else
            m_sequenceEditor.cancel(id);
        if (m_sequenceOpen == id)
            m_sequenceOpen = 0;
    };
    r.sequence = std::move(sequence);
    panel.open(std::move(r));
    m_platform.raise();
}

void App::pumpAskpass()
{
    if (m_askpass.abandoned(m_askpassShown) && m_dialogs.current() && m_dialogs.current()->title == "Credentials")
        m_dialogs.closeCurrent(); // shortcut: a stale Credentials dialog behind another dialog stays until it shows
    const auto request = m_askpass.pending();
    if (!request || request->id == m_askpassShown)
        return;
    m_askpassShown = request->id;
    Form f;
    f.title = "Credentials";
    f.message = request->prompt;
    Field answer;
    answer.kind = request->secret ? Field::Password : Field::Text;
    answer.id = "answer";
    f.add(answer);
    const std::uint64_t id = request->id;
    f.buttons.push_back({"OK", [this, id](Form& form) { m_askpass.answer(id, form.text("answer")); }});
    f.buttons.push_back({"Cancel", [this, id](Form&) { m_askpass.cancel(id); }});
    m_dialogs.open(std::move(f));
}

void App::pumpClone()
{
    switch (m_clone.state()) {
    case core::CloneService::State::Done: {
        const fs::path dest = m_clone.destination();
        // Quiet: while a job runs and a dialog is open the Done state stays and the next frame tries again.
        if (openRepository(dest, true))
            m_clone.reset();
        break;
    }
    case core::CloneService::State::Failed:
        showError("Clone failed", m_clone.error());
        m_clone.reset();
        break;
    case core::CloneService::State::Cancelled:
        m_clone.reset();
        break;
    default:
        break;
    }
}

} // namespace ggui
