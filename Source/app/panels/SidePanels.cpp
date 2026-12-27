#include "panels/SidePanels.hpp"
#include "panels/CommitMenu.hpp"

#include "panels/HistoryPanel.hpp"
#include "shell/App.hpp"
#include "shell/Dialogs.hpp"
#include "shell/RevResolve.hpp"
#include "shell/Theme.hpp"
#include "shell/Widgets.hpp"
#include "util/Ui.hpp"

#include <libgg/Keep.hpp>

#include <IconsMaterialSymbols.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <string_view>
#include <unordered_set>

namespace ggui {

namespace {

// "https://user:secret@host/x" -> "https://user:***@host/x": a tooltip must not show a password.
std::string hidePassword(const std::string& url)
{
    const auto scheme = url.find("://");
    if (scheme == std::string::npos)
        return url;
    const auto start = scheme + 3;
    const auto end = url.find_first_of("/?#", start);
    const auto at = url.rfind('@', end == std::string::npos ? std::string::npos : end); // a raw '@' can be in the password
    if (at == std::string::npos || at < start)
        return url;
    const auto colon = url.find(':', start);
    if (colon == std::string::npos || colon > at)
        return url;
    return url.substr(0, colon + 1) + "***" + url.substr(at);
}

// Row IDs replace '/' with ':' so test references can address them (ref names contain '/').
std::string rowId(std::string id)
{
    std::replace(id.begin(), id.end(), '/', ':');
    return id;
}

// The ID scope of a worktree row. The name is enough while it is unique in the list. The main worktree and a
// linked one can share a name (GG-125): then the path, which is unique, tells them apart.
std::string worktreeRowId(const std::vector<core::WorktreeInfo>& list, const core::WorktreeInfo& w)
{
    const auto sameName = std::count_if(list.begin(), list.end(), [&](const auto& o) { return o.name == w.name; });
    return "worktree_" + (sameName > 1 ? w.name + "@" + rowId(w.path.generic_string()) : w.name);
}

// The refs-panel selection of the rows drawn in one frame. `drawn` collects the rows of this frame; the panel
// moves it into RefSelection::drawn at the end of the frame.
struct SelectionFrame {
    RefSelection& selection;
    std::vector<std::pair<RefKind, std::string>> drawn;
    size_t row = 0; // the position of the row that add() drew last
    // Call before a row is drawn. Returns whether the row is selected.
    bool add(RefKind kind, const std::string& name)
    {
        row = drawn.size();
        drawn.emplace_back(kind, name);
        return selection.contains(kind, name);
    }
    // Call after a row is drawn, with the events of the row.
    void click(bool clicked, RefKind kind, const std::string& name) const
    {
        if (!clicked)
            return;
        const ImGuiIO& io = ImGui::GetIO();
        selection.click(kind, name, io.KeyCtrl, io.KeyShift, row);
    }
};

struct RowEvents {
    bool clicked = false;       // a mouse click on the label (not a hover button, not a double click)
    bool toggle = false;        // Space on the row (Ctrl: only this ref)
    bool doubleClicked = false; // the row itself (only rows with a double-click action react)
    int action = -1;            // the index of the hover button clicked in `acts`
    float labelLeft = 0;        // screen X where the label's text starts
    bool elided = false;        // the label is cut to fit (see BranchLabelParts)
};

// A branch row's label in pieces. Where the whole label does not fit the row, the name and the upstream are cut
// at their start (their ends stay); the link, the counters and the worktree (`link`, `tail`) always stay.
struct BranchLabelParts {
    std::string_view name, link, upstream, tail;
};


// The remote-tracking branches by their name without the remote ("origin/feature/one" is "feature/one").
// A "<remote>/HEAD" ref is not listed.
std::map<std::string, std::vector<const core::RemoteBranchInfo*>> remotesByShortName(const core::Snapshot& snapshot)
{
    std::map<std::string, std::vector<const core::RemoteBranchInfo*>> index;
    for (const auto& r : snapshot.remoteBranches) {
        const std::string prefix = r.remote + "/";
        if (r.name.size() <= prefix.size() || r.name.compare(0, prefix.size(), prefix) != 0)
            continue;
        std::string shortName = r.name.substr(prefix.size());
        if (shortName == "HEAD")
            continue;
        index[std::move(shortName)].push_back(&r);
    }
    return index;
}

// The refs of `index` with the name `shortName`, in the order of `Snapshot::remotes`. The `upstream` ref
// (a full ref name, "origin/main") is added when it is a listed ref that the name does not give.
BranchRemotes branchRemotes(const core::Snapshot& snapshot,
    const std::map<std::string, std::vector<const core::RemoteBranchInfo*>>& index, const std::string& shortName,
    const std::string& upstream)
{
    BranchRemotes result;
    if (const auto it = index.find(shortName); it != index.end())
    {
        for (const auto& remote : snapshot.remotes)
            for (const auto* ref : it->second)
                if (ref->remote == remote.name)
                    result.refs.push_back(ref);
        // A ref of a remote that `Snapshot::remotes` does not list comes last.
        for (const auto* ref : it->second)
            if (std::find(result.refs.begin(), result.refs.end(), ref) == result.refs.end())
                result.refs.push_back(ref);
    }
    if (upstream.empty())
        return result;
    for (const auto& r : snapshot.remoteBranches) {
        if (r.name != upstream)
            continue;
        result.upstream = &r;
        if (std::find(result.refs.begin(), result.refs.end(), &r) == result.refs.end())
            result.refs.push_back(&r);
        break;
    }
    return result;
}

float textWidth(std::string_view text)
{
    return text.empty() ? 0.0f : ImGui::CalcTextSize(text.data(), text.data() + text.size()).x;
}

// Cuts the name and the upstream of `parts` to `room` pixels into `out`. False (and `out` as it was) when the
// label fits as it is, or when cutting the two would not shorten it. Each of the two keeps at least 3 font sizes.
bool fitBranchLabel(const BranchLabelParts& parts, float room, std::string& out)
{
    const float nameWidth = textWidth(parts.name), upstreamWidth = textWidth(parts.upstream);
    const float avail = room - textWidth(parts.link) - textWidth(parts.tail);
    if (nameWidth + upstreamWidth <= avail)
        return false;
    // A part that is at most half of the room stays whole; the other takes the rest. Else they share it.
    float nameRoom = avail * 0.5f, upstreamRoom = avail * 0.5f;
    if (nameWidth <= avail * 0.5f) {
        nameRoom = nameWidth;
        upstreamRoom = avail - nameWidth;
    } else if (upstreamWidth <= avail * 0.5f) {
        upstreamRoom = upstreamWidth;
        nameRoom = avail - upstreamWidth;
    }
    const float least = ImGui::GetFontSize() * 3.0f;
    const std::string name = elideStart(std::string(parts.name), std::max(nameRoom, least));
    const std::string upstream = elideStart(std::string(parts.upstream), std::max(upstreamRoom, least));
    if (name.size() == parts.name.size() && upstream.size() == parts.upstream.size())
        return false;
    out.clear();
    out.reserve(name.size() + parts.link.size() + upstream.size() + parts.tail.size());
    out.append(name).append(parts.link).append(upstream).append(parts.tail);
    return true;
}

// The expand arrow of a row (a local branch with two or more remote refs). `open` is the state of the node:
// ImGui keeps it, and a closed node is the start state. The row sets `open` on each frame.
struct ExpandSlot {
    bool open = false;
};

// A ref row: the label is the row's item (menus and tooltips attach to it). Space on the row toggles its
// visibility in History; a hidden ref has a dimmed label. Rows without a double-click action are plain text. `acts` are the row's hover buttons.
// `dim` is a byte range of the label drawn dimmed (the tail of a short ID); only on a row with a double-click action.
// `parts` (the pieces of `label`): the label is cut at the start of its name where it does not fit the row (`elided`);
// only for a row in view (the others are clipped anyway).
// `dim` must be empty with `parts`.
// `clickable`: the label is a Selectable (a row with a double-click action always is), and a mouse click on it sets
// `RowEvents::clicked`. `selected`: the row shows as selected.
// `expand`: the row has a marker before the label (it must sit in treeLeafBegin/End). A click on the marker, and Right or Left on the
// focused label, open or close the node. The caller draws the child rows when `expand->open` is set.
RowEvents visibilityRow(const std::string& rawId, const std::string& label, bool visible, bool outlined, ImU32 color,
    bool doubleClickable, std::span<const RowAction> acts = {}, std::pair<size_t, size_t> dim = {},
    const BranchLabelParts* parts = nullptr, ExpandSlot* expand = nullptr, bool clickable = false, bool selected = false)
{
    assert(!(parts && dim.second > dim.first) && "dim is a range of the whole label, not of a cut one");
    RowEvents events;
    const std::string id = rowId(rawId);
    ImGui::PushID(id.c_str());
    if (expand) {
        // The marker sits in the room that a tree leaf row leaves for it (see treeLeafBegin), so the labels align.
        // The marker is for the mouse: the label is the row's one nav stop, and the keys act on it (below).
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        expand->open = treeLeafMarker();
        ImGui::PopItemFlag();
    }
    events.labelLeft = ImGui::GetCursorScreenPos().x;
    // The room from the label to the list's edge, less the hover buttons' while the row is hovered;
    // nothing is built while the label fits.
    std::string fitted;
    const std::string* shown = &label;
    if (parts) {
        const float room = ImGui::GetContentRegionAvail().x - rowActionsReserve(acts);
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::IsRectVisible(at, ImVec2(at.x + room, at.y + ImGui::GetTextLineHeight()))
            && ImGui::CalcTextSize(label.c_str()).x > room && fitBranchLabel(*parts, room, fitted)) {
            shown = &fitted;
            events.elided = true;
        }
    }
    ImGui::PushStyleColor(ImGuiCol_Text, visible ? color : ImGui::GetColorU32(ImGuiCol_TextDisabled));
    if (doubleClickable || clickable) {
        // With buttons over it the row must be flagged as overlappable for IsItemHovered() too (Selectable's own
        // AllowOverlap only reaches its click handling): else a double click on a button is also the row's.
        if (!acts.empty())
            ImGui::SetNextItemAllowOverlap();
        const ImGuiSelectableFlags flags = (doubleClickable ? ImGuiSelectableFlags_AllowDoubleClick : 0)
            | (acts.empty() ? 0 : ImGuiSelectableFlags_AllowOverlap);
        bool pressed;
        if (dim.second > dim.first)
            pressed = selectableTextDimRange(*shown, id, dim.first, dim.second, selected, flags);
        else
            pressed = selectableText(*shown, id, selected, flags);
        // A double click on a row with a double-click action is that action, not a click.
        const bool doubleClick = doubleClickable && ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        events.clicked = clickable && pressed && pressSource() == PressSource::Mouse && !doubleClick;
        events.doubleClicked = doubleClick;
    } else {
        if (!acts.empty())
            ImGui::SetNextItemAllowOverlap();
        plainText(*shown, id);
    }
    ImGui::PopStyleColor();
    // Space on the row toggles its visibility, like the menu item Show/Hide in History (Ctrl+Space: only this one).
    if (ImGui::IsItemFocused() && (ImGui::GetIO().KeyMods & ~ImGuiMod_Ctrl) == 0 && ImGui::IsKeyPressed(ImGuiKey_Space, false))
        events.toggle = true;
    if (expand && ImGui::IsItemFocused() && ImGui::GetIO().KeyMods == 0) {
        const bool right = ImGui::IsKeyPressed(ImGuiKey_RightArrow), left = ImGui::IsKeyPressed(ImGuiKey_LeftArrow);
        if ((right && !expand->open) || (left && expand->open)) {
            expand->open = right;
            treeLeafSetOpen(expand->open);
        }
    }
    if (outlined) {
        // Around the text itself: the item spans the row, and is cut at its edge where the text does not fit.
        // The item reaches left of the text by half the item spacing, so the text's own left is used.
        const float left = events.labelLeft, right = left + ImGui::CalcTextSize(shown->c_str()).x;
        ImGui::GetWindowDrawList()->AddRect(ImVec2(left - 2.0f, ImGui::GetItemRectMin().y), ImVec2(right + 2.0f, ImGui::GetItemRectMax().y),
            ImGui::GetColorU32(ImGuiCol_Text), 2.0f, 0, 1.5f);
    }
    if (!acts.empty())
        events.action = rowActions(acts, false, doubleClickable);
    // A click on a hover button is not a click on the label.
    if (events.action >= 0)
        events.clicked = false;
    ImGui::PopID();
    return events;
}


std::vector<std::string> splitSegments(const std::string& name)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (size_t slash; (slash = name.find('/', start)) != std::string::npos; start = slash + 1)
        out.push_back(name.substr(start, slash - start));
    out.push_back(name.substr(start));
    return out;
}

std::vector<NameTree::Entry> buildTree(const std::vector<std::pair<size_t, std::string>>& items)
{
    std::vector<NameTree::Entry> out;
    std::map<std::string, std::vector<std::pair<size_t, std::string>>> groups;
    for (const auto& [index, rest] : items) {
        const auto slash = rest.find('/');
        if (slash == std::string::npos)
            out.push_back({rest, index, {}, false});
        else
            groups[rest.substr(0, slash)].push_back({index, rest});
    }
    for (auto& [first, members] : groups) {
        if (members.size() == 1) {
            out.push_back({members.front().second, members.front().first, {}, false});
            continue;
        }
        // The longest common prefix of whole segments, leaving each member a name below it.
        std::vector<std::string> common = splitSegments(members.front().second);
        common.pop_back();
        for (const auto& m : members) {
            const auto segs = splitSegments(m.second);
            size_t k = 0;
            while (k < common.size() && k + 1 < segs.size() && segs[k] == common[k])
                ++k;
            common.resize(k);
        }
        std::string prefix;
        for (const auto& seg : common)
            prefix += (prefix.empty() ? "" : "/") + seg;
        std::vector<std::pair<size_t, std::string>> below;
        for (const auto& m : members)
            below.push_back({m.first, m.second.substr(prefix.size() + 1)});
        auto children = buildTree(below);
        out.push_back({prefix, 0, std::move(children), true});
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.label < b.label; });
    return out;
}

// Shows or hides `refs` in History. `visible`: the refs are shown now, so they get hidden. Ctrl: only these show.
void toggleRefs(HistoryPanel& history, const std::vector<std::string>& refs, bool visible)
{
    if (ImGui::GetIO().KeyCtrl)
        history.showOnlyRefs(refs);
    else
        history.setRefsVisible(refs, !visible);
}

// The refs of a group row: all visible (hide them next) or not (show them next). None visible: the row is dimmed.
struct RefsState {
    bool all = false;
    bool none = false;
};

RefsState refsState(HistoryPanel& history, std::span<const std::string> refs)
{
    // `all` drives the toggle and uses the stored setting; `none` dims a row and uses what History shows.
    size_t visible = 0, stored = 0;
    for (const auto& r : refs) {
        visible += history.refVisible(r) ? 1 : 0;
        stored += history.refStoredVisible(r) ? 1 : 0;
    }
    return {stored == refs.size(), visible == 0 && !refs.empty()};
}

// The menu item of a ref row or a group row: shows or hides `refs` in History. The ID stays whatever the label says.
// `visible`: the refs are shown, so a click hides them (all visible for a group).
void visibilityMenuItem(HistoryPanel& history, const std::vector<std::string>& refs, bool visible)
{
    if (menuItem(visible ? ICON_MS_VISIBILITY_OFF : ICON_MS_VISIBILITY,
            visible ? "Hide in History###history_visibility" : "Show in History###history_visibility"))
        toggleRefs(history, refs, visible);
}

// The eye hover button of a ref row or a group row, the last one of the row. The icon shows the state now.
// `shown`: the refs are shown (all of them for a group), so a click hides them.
RowAction visibilityAction(bool shown)
{
    return {shown ? ICON_MS_VISIBILITY : ICON_MS_VISIBILITY_OFF, "act_visibility",
        shown ? "Hide in History\nCtrl+click: show only this" : "Show in History\nCtrl+click: show only this"};
}

// The eye button of a group row. Call right after the node's treeNode, which needs TreeAllowOverlap. The ID is
// the node's, as for the rows below it, so the button has the same ID whether the node is open or not.
// `all` comes from the caller's refsState(), so a group row scans its refs once a frame.
void groupVisibilityButton(HistoryPanel& history, const std::vector<std::string>& refs, bool all)
{
    if (refs.empty())
        return;
    const RowAction acts[] = {visibilityAction(all)};
    ImGui::PushOverrideID(ImGui::GetItemID());
    if (rowActions(acts, false, false) == 0)
        toggleRefs(history, refs, all);
    ImGui::PopID();
}

// The tag items: Forget local, and Delete remote on <remote> for each remote that has some of them.
// `names` are the tags in the order of the rows, once each.
// The caller adds the separator before the submenu.
void tagsDeleteMenu(Session& session, const core::Snapshot& snap, const std::vector<std::string>& names)
{
    std::vector<std::string> localNames;
    std::unordered_set<std::string_view> snapTags;
    for (const auto& t : snap.tags)
        snapTags.insert(t.name);
    for (const auto& n : names)
        if (snapTags.count(n))
            localNames.push_back(n);
    const bool free = session.actions().busy().empty();
    if (menuItem(ICON_MS_DELETE, "Forget local", nullptr, false, free && !localNames.empty()))
        session.showDeleteTagsDialog(localNames, "");
    const auto& remoteTags = session.remoteTags();
    for (const auto& r : snap.remotes) {
        // The tags that the remote has. A remote that is not read yet (or failed) may have any of them.
        auto it = remoteTags.find(r.name);
        const bool known = it != remoteTags.end() && it->second.ok;
        std::vector<std::string> onRemote;
        for (const auto& n : names)
            if (!known || it->second.tags.count(n))
                onRemote.push_back(n);
        if (onRemote.empty())
            continue;
        const std::string label = "Delete remote on " + r.name + (it == remoteTags.end() ? " (checking...)" : known ? "" : " (not checked)");
        if (menuItem(ICON_MS_DELETE, label.c_str(), nullptr, false, free))
            session.showDeleteTagsDialog(onRemote, r.name);
    }
}

// The branches below a group row that its Delete menu acts on.
struct GroupDelete {
    Session* session = nullptr;
    const core::Snapshot* snapshot = nullptr; // used with `tags`
    bool tags = false;                      // the group has tags and `names` are tag names
    bool remote = false;                    // the group has remote-tracking branches; `names` are "origin/x"
    std::vector<std::string> names;         // the branches of the group, in row order
    std::vector<std::string> upstreamNames; // the branches of `names` that have an upstream
};

// The context menu of a group row: the Delete menu of the refs below the row. `makeDel` runs only while
// the menu is open: it is costly on a repository with many branches.
void groupMenu(const char* strId, const std::function<GroupDelete()>& makeDel)
{
    if (!beginContextMenu(strId))
        return;
    const GroupDelete del = makeDel ? makeDel() : GroupDelete{};
    if (del.session && !del.names.empty() && del.tags && del.snapshot) {
        tagsDeleteMenu(*del.session, *del.snapshot, del.names);
    } else if (del.session && !del.names.empty() && del.remote) {
        const bool free = del.session->actions().busy().empty();
        if (menuItem(ICON_MS_DELETE, "Delete remote...", nullptr, false, free))
            del.session->showDeleteRemoteBranchesDialog(del.names);
        if (menuItem(ICON_MS_DELETE_SWEEP, "Forget local...", nullptr, false, free))
            del.session->showForgetRefsDialog(del.names);
    } else if (del.session && !del.names.empty()) {
        const bool free = del.session->actions().busy().empty();
        if (menuItem(ICON_MS_DELETE, "Forget local", nullptr, false, free))
            del.session->showDeleteBranchesDialog(del.names, 0);
        if (menuItem(ICON_MS_DELETE, "Delete remote", nullptr, false, free && !del.upstreamNames.empty()))
            del.session->showDeleteBranchesDialog(del.upstreamNames, 1);
        if (menuItem(ICON_MS_DELETE, "Forget local and delete remote", nullptr, false, free))
            del.session->showDeleteBranchesDialog(del.names, 2);
    }
    ImGui::EndPopup();
}

// Branches: group rows act on the full refs below them. `refOf` maps a leaf index to its full refs
// (a local branch has its own ref and its remote-tracking refs).
// `nameOf` maps a leaf index to its branch name. With `session` and `snapshot` set, the menu of a group of
// local or remote-tracking branches has Delete items.
struct GroupRefs {
    HistoryPanel& history;
    std::function<std::vector<std::string>(size_t)> refOf;
    RefKind kind;
    std::function<std::string(size_t)> nameOf;
    Session* session = nullptr;
    const core::Snapshot* snapshot = nullptr;
    // Only for a long list: a leaf far outside the view takes its place without being drawn. `skipRow` does the
    // bookkeeping of the row; it returns false for a row that must be drawn.
    std::function<bool(size_t)> skipRow = {};
    mutable float rowHeight = 0.0f; // of a leaf, from the first one drawn that has no child rows
};

// Lists up to this length draw every row.
constexpr size_t kClipRows = 300;

// The current row is more than a window height away from the view: near rows stay for the keyboard.
bool farFromView(float rowHeight)
{
    const ImRect& clip = ImGui::GetCurrentWindow()->ClipRect;
    const float y = ImGui::GetCursorScreenPos().y;
    return y + rowHeight < clip.Min.y - clip.GetHeight() || y > clip.Max.y + clip.GetHeight();
}

// The full refs of the leaves under `entries`, in the order they are drawn.
void collectRefs(const std::vector<NameTree::Entry>& entries, const GroupRefs& groupRefs, std::vector<std::string>& out)
{
    for (const auto& e : entries) {
        if (e.group)
            collectRefs(e.children, groupRefs, out);
        else
            for (auto& ref : groupRefs.refOf(e.item))
                out.push_back(std::move(ref));
    }
}

// The branch names of the leaves under `entries`, once each, in the order they are drawn.
static void collectNamesSeen(const std::vector<NameTree::Entry>& entries, const GroupRefs& groupRefs,
                             std::vector<std::string>& out, std::unordered_set<std::string>& seen)
{
    for (const auto& e : entries) {
        if (e.group) {
            collectNamesSeen(e.children, groupRefs, out, seen);
            continue;
        }
        std::string name = groupRefs.nameOf(e.item);
        if (seen.insert(name).second)
            out.push_back(std::move(name));
    }
}

void collectNames(const std::vector<NameTree::Entry>& entries, const GroupRefs& groupRefs, std::vector<std::string>& out)
{
    std::unordered_set<std::string> seen(out.begin(), out.end());
    collectNamesSeen(entries, groupRefs, out, seen);
}

// Draws `entries`; `leaf(index, label)` draws one ref. Groups open by default and while filtering. With `groupRefs`,
// a group row has a menu that shows or hides the refs of its leaves, and its label is dimmed while all are hidden.
template <typename Leaf>
void drawTree(const std::vector<NameTree::Entry>& entries, const std::string& idPrefix, bool filtering, Leaf&& leaf,
    const GroupRefs* groupRefs = nullptr)
{
    for (const auto& e : entries) {
        if (!e.group) {
            const TreeLeaf place = treeLeafBegin();
            const float top = ImGui::GetCursorScreenPos().y;
            if (groupRefs && groupRefs->rowHeight > 0.0f && farFromView(groupRefs->rowHeight) && groupRefs->skipRow
                && groupRefs->skipRow(e.item)) {
                ImGui::Dummy(ImVec2(0.0f, groupRefs->rowHeight - ImGui::GetStyle().ItemSpacing.y));
            } else {
                leaf(e.item, e.label);
                const float height = ImGui::GetCursorScreenPos().y - top;
                if (groupRefs && groupRefs->rowHeight == 0.0f && height < 2.0f * ImGui::GetTextLineHeightWithSpacing())
                    groupRefs->rowHeight = height;
            }
            treeLeafEnd(place);
            continue;
        }
        const std::string id = idPrefix + e.label + "/";
        if (groupRefs && e.refs.empty())
            collectRefs(e.children, *groupRefs, e.refs);
        const std::vector<std::string>& below = e.refs;
        if (filtering)
            treeSetNextOpen(true);
        // A group's name is cut at its start where it does not fit; the tooltip has the whole name.
        std::string fitted;
        const RowAction eye[] = {visibilityAction(true)}; // only its width counts
        const float room = ImGui::GetContentRegionAvail().x - treeLabelOffset() - (below.empty() ? 0.0f : rowActionsReserve(eye));
        const ImVec2 at = ImGui::GetCursorScreenPos();
        if (ImGui::IsRectVisible(at, ImVec2(at.x + std::max(room, 1.0f), at.y + ImGui::GetTextLineHeight()))
            && ImGui::CalcTextSize(e.label.c_str()).x > room) {
            fitted = elideStart(e.label, std::max(room, ImGui::GetFontSize() * 3.0f));
            if (fitted.size() == e.label.size())
                fitted.clear();
        }
        bool open;
        RefsState state;
        {
            const SectionHeaderColors neutral;
            if (groupRefs)
                state = refsState(groupRefs->history, below);
            const bool hidden = state.none;
            if (hidden)
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(ImGuiCol_TextDisabled));
            open = treeNode(((fitted.empty() ? e.label : fitted) + "###group_" + rowId(id)).c_str(), !e.children.empty(),
                TreeDefaultOpen | TreeAllowOverlap);
            if (hidden)
                ImGui::PopStyleColor();
        }
        if (groupRefs) {
            groupVisibilityButton(groupRefs->history, below, state.all);
            const auto makeDel = [&] {
            GroupDelete del;
            if (groupRefs->kind == RefKind::LocalBranch && groupRefs->session && groupRefs->snapshot) {
                del.session = groupRefs->session;
                collectNames(e.children, *groupRefs, del.names);
                for (const auto& name : del.names) {
                    const auto* b = groupRefs->snapshot->findBranch(name);
                    if (b && !b->upstream.empty())
                        del.upstreamNames.push_back(name);
                }
            } else if (groupRefs->kind == RefKind::Tag && groupRefs->session && groupRefs->snapshot) {
                del.session = groupRefs->session;
                del.snapshot = groupRefs->snapshot;
                del.tags = true;
                collectNames(e.children, *groupRefs, del.names);
            } else if (groupRefs->kind == RefKind::RemoteBranch && groupRefs->session) {
                del.session = groupRefs->session;
                del.remote = true;
                collectNames(e.children, *groupRefs, del.names);
            }
            return del;
            };
            groupMenu(("##group_menu_" + rowId(id)).c_str(), makeDel);
        }
        if (!fitted.empty() && itemHoveredForTooltip())
            tooltip("%s", e.label.c_str());
        if (open) {
            drawTree(e.children, id, filtering, leaf, groupRefs);
            treeNodeEnd();
        }
    }
}

// Pull in a remote's menu and on its row: only for the current branch when it tracks this remote.
bool remotePullable(const core::Snapshot& snap, const core::RemoteInfo& r, bool free)
{
    const auto* current = snap.currentBranch();
    return free && current && current->upstream.rfind(r.name + "/", 0) == 0;
}

// The Remotes panel's menu for a remote; also on the remote's node in Branches (remote-level items
// only: a remote-tracking branch has its own branch menu).
void remoteMenuItems(Session& session, const core::RemoteInfo& r)
{
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    const auto snap = session.snapshot();
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy name"))
        ImGui::SetClipboardText(r.name.c_str());
    if (menuItem(ICON_MS_LINK, "Copy URL", nullptr, false, !r.url.empty()))
        ImGui::SetClipboardText(r.url.c_str());
    ImGui::Separator();
    if (menuItem(ICON_MS_DOWNLOAD, "Fetch", nullptr, false, free))
        actions.fetch(r.name, false, false);
    if (menuItem(ICON_MS_DELETE_SWEEP, "Fetch and prune", nullptr, false, free))
        actions.fetch(r.name, true, false);
    if (menuItem(ICON_MS_DOWNLOAD, "Fetch more...", nullptr, false, free))
        session.showFetchMoreDialog(r.name);
    if (menuItem(ICON_MS_DELETE_SWEEP, "Forget local...", nullptr, false, free))
        session.showForgetDialog(r.name);
    if (menuItem(ICON_MS_ARROW_DOWNWARD, "Pull", nullptr, false, remotePullable(*snap, r, free)))
        actions.pull(PullMode::Config);
    bool prune = r.pruneOnFetch;
    if (menuItem(ICON_MS_DELETE_SWEEP, "Prune on fetch", nullptr, &prune, free))
        actions.setPruneOnFetch(r.name, prune);
    if (menuItem(ICON_MS_EDIT, "Edit URL...", nullptr, false, free))
        session.showEditRemoteDialog(r.name);
    if (menuItem(ICON_MS_DELETE, "Remove remote", nullptr, false, free)) {
        Form f;
        f.title = "Remove remote";
        f.message = "Remove the remote '" + r.name + "' and its remote-tracking branches?";
        const std::string name = r.name;
        f.buttons.push_back({"Remove remote",[&actions, name](Form&) { actions.removeRemote(name); }});
        f.buttons.back().danger = true;
        f.buttons.push_back({"Cancel", {}});
        session.app().dialogs().open(std::move(f));
    }
}

// Push on a local branch's row or menu: to its upstream, or the Push to... dialog without one.
void pushBranch(Session& session, const core::BranchInfo& b)
{
    if (!b.remoteBranchPart().empty()) {
        session.actions().push(b.upstreamRemote, b.name, b.remoteBranchPart(), false, false);
    } else {
        session.showPushToDialog(b.name);
    }
}

// Check out on a remote-tracking branch's row or menu: a local branch of that name is checked out (after it
// is fast-forwarded to the remote-tracking branch, when it is strictly behind);
// otherwise the Create branch dialog opens (name: the short name, at: the remote-tracking branch, with the
// check out on); nothing is created before the user confirms.
void checkoutRemoteBranch(Session& session, const core::Snapshot& snapshot, const core::RemoteBranchInfo& r)
{
    const std::string shortName = r.name.substr(std::min(r.name.size(), r.remote.size() + 1));
    if (snapshot.findBranch(shortName))
        session.actions().checkout(shortName, false, false, false, {}, r.name);
    else
        session.showCreateBranchDialog(r.name, shortName);
}

// Which items of a remote-tracking branch menu show.
struct RemoteMenuOptions {
    bool checkout;                           // Check out
    bool createLocal;                        // Create local branch...
    const core::BranchInfo* setUpstreamFor;  // when set: "Set as upstream" for this local branch
    bool forget = false;                     // Forget...: remove the local ref only
};

// The items of the menu of a remote-tracking branch. The History panel, the Branches panel and the
// "Remote <name>" submenu of a local branch share it.
void remoteRefMenuItems(Session& session, const core::Snapshot& snap, const core::RemoteBranchInfo& r, RemoteMenuOptions options)
{
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    const std::string shortName = r.name.substr(std::min(r.name.size(), r.remote.size() + 1));
    const bool headAttached = !snap.headDetached && !snap.headUnborn;
    if (menuItem(ICON_MS_MY_LOCATION, "Reveal"))
        session.revealCommit(r.target);
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy name"))
        ImGui::SetClipboardText(shortName.c_str());
    ImGui::Separator();
    if (options.checkout) {
        // A local branch of that name is checked out; otherwise the Create branch dialog opens (so "...").
        const std::string checkoutLabel = snap.findBranch(shortName) ? "Check out###check_out" : "Check out...###check_out";
        if (menuItem(ICON_MS_SWAP_HORIZ, checkoutLabel.c_str(), nullptr, false, free))
            checkoutRemoteBranch(session, snap, r);
    }
    if (options.createLocal && menuItem(ICON_MS_ADD, "Create local branch...", nullptr, false, free))
        session.showCreateBranchDialog(r.name, shortName);
    if (menuItem(ICON_MS_ADD, "Create branch...", nullptr, false, free))
        session.showCreateBranchDialog(r.name);
    if (menuItem(ICON_MS_MERGE, "Merge into HEAD...", nullptr, false, free && !snap.headUnborn))
        showMergeDialog(session, "refs/remotes/" + r.name);
    if (menuItem(ICON_MS_LOW_PRIORITY, "Rebase HEAD onto branch", nullptr, false, free && headAttached))
        actions.rebaseHeadOnto("refs/remotes/" + r.name);
    if (const core::BranchInfo* local = options.setUpstreamFor;
        local && menuItem(ICON_MS_LINK, "Set as upstream", nullptr, false, free && local->upstream != r.name))
        actions.setUpstream(local->name, r.name);
    ImGui::Separator();
    if (menuItem(ICON_MS_DELETE, "Delete remote...", nullptr, false, free))
        session.showDeleteRemoteBranchDialog(r.name);
    if (options.forget && menuItem(ICON_MS_DELETE_SWEEP, "Forget local...",nullptr, false, free))
        session.showForgetRefsDialog({r.name});
}

// The child rows of an open local branch node: one for each remote ref of the branch, under the row, at the
// start of its label. The ID of a row is "remote_<remote>" in the ID scope of the branch row. A row has no
// visibility item (the menu of the branch covers it) and no hover button. A row is selectable (RemoteBranch). Its menu is the one of the ref with Set as upstream.
void drawRemoteChildren(Session& session, const core::Snapshot& snap, HistoryPanel& history, const core::BranchInfo& b,
    const BranchRemotes& remotes, ImU32 color, SelectionFrame& selection)
{
    ImGui::PushID(rowId("branch_" + b.name).c_str());
    for (const auto* r : remotes.refs) {
        const TreeLeaf place = treeLeafBegin();
        // The usual ref is "<remote>/<branch>": its row shows the remote and has the ID "remote_<remote>". Another
        // ref (the upstream "origin/other" of "main") shows its whole name and has the ID "remote_<ref name>". A
        // remote has one usual ref, and ref names differ, so the IDs differ.
        const bool usual = r->name == r->remote + "/" + b.name;
        const std::string head = (usual ? r->remote : r->name) + "  ";
        std::string label = head + r->target.shortHex(kShortIdLength);
        if (r == remotes.upstream)
            label += "  (upstream)";
        const std::string id = rowId("remote_" + (usual ? r->remote : r->name));
        // A ref hidden in History is grey, like the rows of the remote-tracking branches.
        ImGui::PushStyleColor(ImGuiCol_Text, history.refVisible("refs/remotes/" + r->name) ? color : ImGui::GetColorU32(ImGuiCol_TextDisabled));
        // The item spans the room to the list's edge, not the text: a long label (cut by the edge) keeps its item in view.
        const bool selected = selection.add(RefKind::RemoteBranch, r->name);
        const bool pressed = selectableTextDimRange(label, id, head.size() + kIdPrefixLength, head.size() + kShortIdLength, selected,
            ImGuiSelectableFlags_None, ImVec2(std::max(ImGui::GetContentRegionAvail().x, 1.0f), 0.0f));
        selection.click(pressed && pressSource() == PressSource::Mouse, RefKind::RemoteBranch, r->name);
        ImGui::PopStyleColor();
        if (beginContextMenu(("##remote_ref_menu_" + id).c_str())) {
            remoteRefMenuItems(session, snap, *r, {false, false, &b});
            ImGui::EndPopup();
        }
        treeLeafEnd(place);
    }
    ImGui::PopID();
}

} // namespace

// ---- Branches -----------------------------------------------------------------------------------

bool RefSelection::contains(RefKind rowKind, const std::string& name) const
{
    return kind == rowKind && names.count(name) != 0;
}

void RefSelection::click(RefKind rowKind, const std::string& name, bool ctrl, bool shift, size_t row)
{
    if (kind != rowKind) {
        names.clear();
        anchor.clear();
        kind = rowKind;
    }
    // The position in `drawn` of the row `name` near `hint`: the row at `hint` when it is this row, else the nearest one.
    const auto find = [&](const std::string& rowName, size_t hint) {
        size_t best = SIZE_MAX;
        for (size_t i = 0; i < drawn.size(); ++i) {
            if (drawn[i].first != kind || drawn[i].second != rowName)
                continue;
            if (best == SIZE_MAX || (i > hint ? i - hint : hint - i) < (best > hint ? best - hint : hint - best))
                best = i;
        }
        return best;
    };
    if (shift && !anchor.empty()) {
        // The range runs over the drawn rows from the anchor row to this row. A name that is drawn twice counts once.
        const size_t to = find(name, row);
        const size_t from = to == SIZE_MAX ? SIZE_MAX : find(anchor, anchorRow);
        if (from != SIZE_MAX) {
            if (!ctrl)
                names.clear();
            anchorRow = from;
            for (size_t i = std::min(from, to); i <= std::max(from, to); ++i)
                if (drawn[i].first == kind)
                    names.insert(drawn[i].second);
            return;
        }
    }
    anchorRow = row;
    if (ctrl) {
        // The anchor stays when the row leaves the selection: a Shift-click still starts from it.
        if (names.erase(name) == 0) {
            names.insert(name);
            anchor = name;
        }
        return;
    }
    names = {name};
    anchor = name;
}

void RefSelection::prune()
{
    std::unordered_set<std::string_view> drawnNames;  // views into `drawn`, which stays unchanged here
    for (const auto& row : drawn)
        if (row.first == kind)
            drawnNames.insert(row.second);
    const auto has = [&](const std::string& name) { return drawnNames.count(name) != 0; };
    std::erase_if(names, [&](const std::string& name) { return !has(name); });
    // The anchor stays while its row is drawn, also when the row is not selected.
    if (!anchor.empty() && !has(anchor))
        anchor.clear();
}

void RefSelection::clear()
{
    names.clear();
    anchor.clear();
    anchorRow = 0;
}

void branchMenuItems(Session& session, const core::Snapshot& snap, const core::BranchInfo& b, bool withVisibility)
{
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    const bool hasRemotes = !snap.remotes.empty();
    if (menuItem(ICON_MS_MY_LOCATION, "Reveal"))
        session.revealCommit(b.target);
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy name"))
        ImGui::SetClipboardText(b.name.c_str());
    const BranchRemotes remotes = branchRemotes(snap, remotesByShortName(snap), b.name, b.upstream);
    // Not on a row of Branches: the row has the eye button.
    if (withVisibility) {
        // The same refs as that button: the branch and its remote-tracking refs.
        std::vector<std::string> refs{"refs/heads/" + b.name};
        for (const auto* r : remotes.refs)
            refs.push_back("refs/remotes/" + r->name);
        visibilityMenuItem(session.history(), refs, session.history().refStoredVisible(refs.front()));
    }
    ImGui::Separator();
    if (menuItem(ICON_MS_SWAP_HORIZ, "Check out", nullptr, false, free && !b.isHead))
        actions.checkout(b.name, false);
    if (menuItem(ICON_MS_ADD, "Create branch...", nullptr, false, free))
        session.showCreateBranchDialog(b.name);
    const bool headAttached = !snap.headDetached && !snap.headUnborn;
    if (menuItem(ICON_MS_MERGE, "Merge into HEAD...", nullptr, false, free && !b.isHead && !snap.headUnborn))
        showMergeDialog(session, "refs/heads/" + b.name);
    if (menuItem(ICON_MS_LOW_PRIORITY, "Rebase HEAD onto branch", nullptr, false, free && !b.isHead && headAttached))
        actions.rebaseHeadOnto("refs/heads/" + b.name);
    if (menuItem(ICON_MS_LOW_PRIORITY, "Interactive rebase onto...", nullptr, false, free))
        showInteractiveRebaseDialog(session, b.name);
    if (b.isHead)
        disabledMenuItem(ICON_MS_OPEN_IN_NEW, "Check out in new worktree...", "Checked out in this worktree");
    else if (!b.worktree.empty())
        disabledMenuItem(ICON_MS_OPEN_IN_NEW, "Check out in new worktree...", ("Checked out in " + b.worktree).c_str());
    else if (menuItem(ICON_MS_OPEN_IN_NEW, "Check out in new worktree...", nullptr, false, free))
        session.showAddWorktreeDialog(1, b.name);
    if (b.upstreamLocal)
        disabledMenuItem(ICON_MS_UPLOAD, "Push", "The upstream is a local branch");
    else if (menuItem(ICON_MS_UPLOAD, "Push", nullptr, false, free && hasRemotes))
        pushBranch(session, b);
    if (menuItem(ICON_MS_UPLOAD, "Push to...", nullptr, false, free && hasRemotes))
        session.showPushToDialog(b.name);
    if (menuItem(ICON_MS_ARROW_DOWNWARD, "Pull", nullptr, false, free && b.isHead && !b.upstream.empty()))
        actions.pull(PullMode::Config);
    if (menuItem(ICON_MS_SYNC_ALT, "Reconcile with remote or branch...", nullptr, false, free && b.isHead)) {
        Form f;
        f.title = "Reconcile";
        f.message = b.upstream.empty() ? b.name + " has no upstream: name the branch to reconcile with."
                                       : b.name + " and " + b.upstream + " have diverged.";
        f.add(commitInfo(session, "HEAD (" + b.name + ")", b.target));
        f.add(commitField(session, "with", "Reconcile with (branch, tag or commit)", b.upstream));
        Field how{Field::Combo, "how", "How"};
        how.options = {"Rebase my commits onto it", "Merge it in"};
        f.add(how);
        Session* s = &session;
        // A short name can also be a tag, which git prefers: an unchanged prefill is used by its full ref name.
        f.buttons.push_back({"Reconcile",
            [s, upstream = b.upstream, gone = b.upstreamGone](Form& form) {
                std::string with = gg::trim(form.text("with"));
                if (!upstream.empty() && !gone && with == upstream)
                    with = upstreamRef(upstream);
                if (form.choice("how") == 0)
                    s->actions().rebaseHeadOnto(with);
                else
                    s->actions().mergeIntoHead(with, {});
            },
            [](const Form& form) { return !gg::trim(form.text("with")).empty(); }});
        f.buttons.push_back({"Cancel", {}});
        session.app().dialogs().open(std::move(f));
    }
    ImGui::Separator();
    if (menuItem(ICON_MS_DRIVE_FILE_RENAME_OUTLINE, "Rename...", nullptr, false, free))
        session.showRenameBranchDialog(b.name);
    if (menuItem(ICON_MS_DELETE, "Forget local", nullptr, false, free && !b.isHead))
        session.showDeleteBranchDialog(b.name, 0);
    if (menuItem(ICON_MS_DELETE, "Delete remote", nullptr, false, free && !b.upstream.empty()))
        session.showDeleteBranchDialog(b.name, 1);
    if (menuItem(ICON_MS_DELETE, "Forget local and delete remote", nullptr, false, free && !b.isHead))
        session.showDeleteBranchDialog(b.name, 2);
    ImGui::Separator();
    if (menuItem(ICON_MS_LINK, "Set upstream...", nullptr, false, free))
        session.showSetUpstreamDialog(b.name);
    if (menuItem(ICON_MS_LINK_OFF, "Unset upstream", nullptr, false, free && !b.upstream.empty()))
        actions.unsetUpstream(b.name);
    if (menuItem(ICON_MS_FAST_FORWARD, "Fast-forward to upstream", nullptr, false, free && !b.upstream.empty() && b.behind > 0 && b.ahead == 0))
        actions.fastForward(b.name);
    // The remote-tracking branch of this branch: its menu without Check out and Create local branch (the
    // local branch exists). The submenu shows for exactly one such ref; with more, the child rows of the branch
    // in the Branches panel have the menus.
    if (remotes.refs.size() == 1) {
        ImGui::Separator();
        if (beginMenu(ICON_MS_CLOUD, ("Remote " + remotes.refs.front()->remote).c_str(), true)) {
            remoteRefMenuItems(session, snap, *remotes.refs.front(), {false, false, &b});
            ImGui::EndMenu();
        }
    }
}

void BranchesPanel::branchMenu(const core::BranchInfo& b, const std::vector<std::vector<std::string>>& allRefs)
{
    if (!beginContextMenu(("##branch_menu_" + rowId(b.name)).c_str()))
        return;
    // A row of a selection of two or more local branches has the menu of the selection. Other rows keep the single menu.
    const RefSelection& sel = m_selection;
    if (sel.kind == RefKind::LocalBranch && sel.names.size() >= 2 && sel.names.count(b.name)) {
        // The selected branches in the order of the rows, with their full refs.
        std::vector<std::string> names;
        std::vector<std::string> upstreamNames;
        std::vector<std::string> selectedRefs;
        for (const auto& row : sel.drawn) {
            if (row.first != RefKind::LocalBranch || !sel.names.count(row.second))
                continue;
            for (size_t i = 0; i < m_snapshot->branches.size(); ++i) {
                const auto& sb = m_snapshot->branches[i];
                if (sb.name != row.second)
                    continue;
                names.push_back(sb.name);
                if (!sb.upstream.empty())
                    upstreamNames.push_back(sb.name);
                selectedRefs.insert(selectedRefs.end(), allRefs[i].begin(), allRefs[i].end());
                break;
            }
        }
        const bool free = m_session.actions().busy().empty();
        visibilityMenuItem(m_session.history(), selectedRefs, refsState(m_session.history(), selectedRefs).all);
        ImGui::Separator();
        if (menuItem(ICON_MS_DELETE, "Forget local", nullptr, false, free))
            m_session.showDeleteBranchesDialog(names, 0);
        if (menuItem(ICON_MS_DELETE, "Delete remote", nullptr, false, free && !upstreamNames.empty()))
            m_session.showDeleteBranchesDialog(upstreamNames, 1);
        if (menuItem(ICON_MS_DELETE, "Forget local and delete remote", nullptr, false, free))
            m_session.showDeleteBranchesDialog(names, 2);
        ImGui::EndPopup();
        return;
    }
    branchMenuItems(m_session, *m_snapshot, b);
    ImGui::EndPopup();
}

void remoteBranchMenuItems(Session& session, const core::Snapshot& snap, const core::RemoteBranchInfo& r, bool withVisibility)
{
    remoteRefMenuItems(session, snap, r, {true, true, nullptr, true});
    if (withVisibility) {
        ImGui::Separator();
        const std::vector<std::string> refs{"refs/remotes/" + r.name};
        visibilityMenuItem(session.history(), refs, session.history().refStoredVisible(refs.front()));
    }
}

void BranchesPanel::remoteBranchMenu(const core::RemoteBranchInfo& r)
{
    if (!beginContextMenu(("##rbranch_menu_" + rowId(r.name)).c_str()))
        return;
    // A row of a selection of two or more remote-tracking branches has the menu of the selection.
    const RefSelection& sel = m_selection;
    if (sel.kind == RefKind::RemoteBranch && sel.names.size() >= 2 && sel.names.count(r.name)) {
        // The selected branches in the order of the rows: "origin/x" and the full refs, once each.
        std::vector<std::string> names;
        std::vector<std::string> selectedRefs;
        std::unordered_set<std::string_view> seen;
        for (const auto& row : sel.drawn)
            if (row.first == RefKind::RemoteBranch && sel.names.count(row.second) && seen.insert(row.second).second) {
                names.push_back(row.second);
                selectedRefs.push_back("refs/remotes/" + row.second);
            }
        const bool free = m_session.actions().busy().empty();
        visibilityMenuItem(m_session.history(), selectedRefs, refsState(m_session.history(), selectedRefs).all);
        ImGui::Separator();
        if (menuItem(ICON_MS_DELETE, "Delete remote...", nullptr, false, free))
            m_session.showDeleteRemoteBranchesDialog(names);
        if (menuItem(ICON_MS_DELETE_SWEEP, "Forget local...", nullptr, false, free))
            m_session.showForgetRefsDialog(names);
        ImGui::EndPopup();
        return;
    }
    remoteBranchMenuItems(m_session, *m_snapshot, r);
    ImGui::EndPopup();
}

// The menu of a kept commit (a row of the Detached node): History's commit actions on it.
void keptMenuItems(Session& session, const core::KeptInfo& k, bool current, const IdSlot& idSlot)
{
    captureIdCopyClick(idSlot);
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    const std::string hex = k.id.hex();
    if (menuItem(ICON_MS_SWAP_HORIZ, "Check out", nullptr, false, free && !current))
        actions.checkout(hex, true);
    if (menuItem(ICON_MS_ADD, "Create branch here...", nullptr, false, free))
        session.showCreateBranchDialog(hex);
    if (menuItem(ICON_MS_MY_LOCATION, "Reveal"))
        session.revealCommit(k.id);
    idCopyMenuItem(hex);
    ImGui::Separator();
    if (menuItem(ICON_MS_DELETE_FOREVER, "Discard commit...", nullptr, false, free))
        showAbandonDialog(session, k.id);
}

void BranchesPanel::keptMenu(const core::KeptInfo& k, bool current, const IdSlot& idSlot)
{
    if (!beginContextMenu(("##kept_menu_" + k.id.hex()).c_str()))
        return;
    keptMenuItems(m_session, k, current, idSlot);
    ImGui::EndPopup();
}

// The top of the Branches and Tags panels: the window, the create button, the selection prune and the Esc hotkey.
// Returns false when the window is closed or collapsed (it is ended then).
static bool drawRefListHeader(bool* open, const char* panelName, const char* createLabel, const char* createTooltip,
    Session& session, RefSelection& selection, const std::function<void()>& create)
{
    if (!ImGui::Begin(panelName, open)) {
        ImGui::End();
        return false;
    }
    const bool free = session.actions().busy().empty();
    ImGui::BeginDisabled(!free || session.snapshot()->head.isNull());
    if (ImGui::Button(createLabel))
        create();
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("%s", createTooltip);
    // The selection keeps the rows that the last frame drew. The caller collects its own rows.
    selection.prune();
    // Esc drops the selection (not while a popup is open or the filter field takes the key).
    if (!selection.names.empty() && !ImGui::GetIO().WantTextInput
        && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) && hotkey(ImGuiKey_Escape))
        selection.clear();
    return true;
}

void BranchesPanel::draw(bool* open)
{
    if (!drawRefListHeader(open, panel::Branches, ICON_MS_ADD "###create_branch", "Create branch at HEAD...", m_session, m_selection, [&] { m_session.showCreateBranchDialog(m_snapshot->head.hex()); }))
        return;
    const bool free = m_session.actions().busy().empty();
    auto& history = m_session.history();
    SelectionFrame selection{m_selection, {}};
    selection.drawn.reserve(m_selection.drawn.size());
    // Show all / Hide all: every local and remote-tracking branch and kept commit in History.
    const auto all = [&] {
        std::vector<std::string> refs;
        for (const auto& b : m_snapshot->branches)
            refs.push_back("refs/heads/" + b.name);
        for (const auto& r : m_snapshot->remoteBranches)
            refs.push_back("refs/remotes/" + r.name);
        for (const auto& k : m_snapshot->kept)
            refs.push_back(gg::keep::refName(k.id.hex()));
        return refs;
    };
    // The menu of both buttons: what to do with a branch that appears later (after a fetch, say). A group of
    // hidden branches hides its new branches whatever this says.
    auto newBranchMenu = [&](const char* id) {
        if (!beginContextMenu(id))
            return;
        bool& hideNew = m_session.app().settings().data().branchesHideNew;
        if (menuItem(ICON_MS_VISIBILITY, "Show new branches", nullptr, !hideNew) && hideNew) {
            hideNew = false;
            Settings::markViewDirty();
        }
        if (menuItem(ICON_MS_VISIBILITY_OFF, "Hide new branches", nullptr, hideNew) && !hideNew) {
            hideNew = true;
            Settings::markViewDirty();
        }
        ImGui::EndPopup();
    };
    sameLineIfFits(ImGui::GetFrameHeight());
    if (ImGui::Button(ICON_MS_VISIBILITY "###show_all_branches"))
        history.setRefsVisible(all(), true);
    if (itemHoveredForTooltip())
        tooltip("Show all branches in History (right-click: new branches)");
    newBranchMenu("##show_all_menu");
    sameLineIfFits(ImGui::GetFrameHeight());
    if (ImGui::Button(ICON_MS_VISIBILITY_OFF "###hide_all_branches"))
        history.setRefsVisible(all(), false);
    if (itemHoveredForTooltip())
        tooltip("Hide all branches in History (right-click: new branches)");
    newBranchMenu("##hide_all_menu");
    sameLineIfFits(ImGui::GetFontSize() * 6);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##branch_filter", ICON_MS_SEARCH " Filter", &m_filter.text);
    if (itemHoveredForTooltip())
        tooltip("Comma separates terms. All terms must match. A leading - excludes a term. Use \\ before , or - to match it as text.");
    const FilterExpr& filter = m_filter.expr();
    const Palette& p = theme().palette();
    const bool filtering = !filter.empty();
    // Rows keep IDs directly under the window ("branch_<name>") whatever group they sit in.
    const ImGuiID windowId = ImGui::GetCurrentWindow()->ID;
    // Only the list scrolls: the controls above stay put.
    beginList();

    // The rows depend on the snapshot (onSnapshot drops the cache) and the filter text only.
    if (!m_rows.valid || m_rows.filter != m_filter.text) {
        ++m_rows.rebuilds;
        m_rows.valid = true;
        m_rows.filter = m_filter.text;
        auto& locals = m_rows.locals;
        locals.clear();
        for (size_t i = 0; i < m_snapshot->branches.size(); ++i)
            if (filter.matches(m_snapshot->branches[i].name))
                locals.push_back({i, m_snapshot->branches[i].name});
        // The refs of a local branch row: the branch and its remote-tracking refs.
        m_rows.localRefs.assign(m_snapshot->branches.size(), {});
        m_rows.localRemotes.assign(m_snapshot->branches.size(), {});
        const auto remoteIndex = remotesByShortName(*m_snapshot);
        for (size_t i = 0; i < m_rows.localRefs.size(); ++i) {
            const auto& b = m_snapshot->branches[i];
            m_rows.localRemotes[i] = branchRemotes(*m_snapshot, remoteIndex, b.name, b.upstream);
            m_rows.localRefs[i].push_back("refs/heads/" + b.name);
            for (const auto* r : m_rows.localRemotes[i].refs)
                m_rows.localRefs[i].push_back("refs/remotes/" + r->name);
        }
        m_rows.localTree = buildTree(locals);
        // Remote-tracking branches under their remote.
        std::map<std::string, std::vector<std::pair<size_t, std::string>>> byRemote;
        for (size_t i = 0; i < m_snapshot->remoteBranches.size(); ++i) {
            const auto& r = m_snapshot->remoteBranches[i];
            if (filter.matches(r.name))
                byRemote[r.remote].push_back({i, r.name.substr(std::min(r.name.size(), r.remote.size() + 1))});
        }
        m_rows.remoteTrees.clear();
        m_rows.remoteRefs.clear();
        for (const auto& [remote, list] : byRemote)
            m_rows.remoteTrees[remote] = buildTree(list);
    }
    const auto& localRefs = m_rows.localRefs;
    const auto& localRemotes = m_rows.localRemotes;
    const GroupRefs localGroupRefs{history, [&](size_t index) { return localRefs[index]; }, RefKind::LocalBranch,
        [&](size_t index) { return m_snapshot->branches[index].name; }, &m_session, m_snapshot.get(),
        m_snapshot->branches.size() <= kClipRows ? std::function<bool(size_t)>() : [&](size_t index) {
            if (localRemotes[index].refs.size() >= 2)
                return false; // it can have child rows
            selection.add(RefKind::LocalBranch, m_snapshot->branches[index].name);
            return true;
        }};
    drawTree(m_rows.localTree, "local:", filtering, [&](size_t index, const std::string& shortName) {
        const auto& b = m_snapshot->branches[index];
        const BranchRemotes& branchRemoteRefs = localRemotes[index];
        // Two or more remote refs: an expandable node, and the refs are its child rows (no "@" suffix).
        const bool expandable = branchRemoteRefs.refs.size() >= 2;
        std::string link, tail, remote;
        // One remote ref and no upstream: the suffix names the ref. The counters need an upstream.
        if (b.upstream.empty() && branchRemoteRefs.refs.size() == 1) {
            remote = branchRemoteRefs.refs.front()->name;
            link = "@";
        }
        if (!b.upstream.empty()) {
            if (!expandable) {
                remote = trackedName(b.name, b.upstream, b.upstreamRemote);
                link = "@";
            }
            if (b.upstreamGone)
                tail += " (gone)";
            if (b.ahead)
                tail += " " ICON_MS_ARROW_UPWARD_ALT + core::countText(b.ahead);
            if (b.behind)
                tail += " " ICON_MS_ARROW_DOWNWARD_ALT + core::countText(b.behind);
        }
        if (!b.worktree.empty())
            tail += "  [" + b.worktree + "]";
        const std::string label = shortName + link + remote + tail;
        const BranchLabelParts parts{shortName, link, remote, tail};
        const std::string& full = localRefs[index].front();
        ImGui::PushOverrideID(windowId);
        // The hover buttons do what the menu's Check out and Push do.
        const RowAction acts[] = {
            {ICON_MS_SWAP_HORIZ, "act_checkout", "Check out", free && !b.isHead, !b.isHead},
            {ICON_MS_UPLOAD, "act_push", "Push", free && !m_snapshot->remotes.empty()},
            visibilityAction(history.refStoredVisible(full)),
        };
        ExpandSlot expand;
        const RowEvents events = visibilityRow("branch_" + b.name, label, history.refVisible(full), b.isHead,
            b.isHead ? p.branchCurrentText : ImGui::GetColorU32(ImGuiCol_Text), true, acts, {}, &parts,
            expandable ? &expand : nullptr, true, selection.add(RefKind::LocalBranch, b.name));
        selection.click(events.clicked, RefKind::LocalBranch, b.name);
        if ((shortName != b.name || events.elided) && itemHoveredForTooltip()) {
            if (events.elided && !b.upstream.empty())
                tooltip("%s\n%s %s", b.name.c_str(), ICON_MS_ARROW_RIGHT_ALT, b.upstream.c_str());
            else if (events.elided && !remote.empty())
                tooltip("%s\n%s %s", b.name.c_str(), ICON_MS_ARROW_RIGHT_ALT, remote.c_str());
            else
                tooltip("%s", b.name.c_str());
        }
        // Space on the row shows or hides the branch and its remote-tracking refs together.
        if (events.toggle)
            toggleRefs(history, localRefs[index], history.refStoredVisible(full));
        // Double-click checks the branch out.
        if (events.doubleClicked && free && !b.isHead)
            m_session.actions().checkout(b.name, false);
        if (events.action == 0)
            m_session.actions().checkout(b.name, false);
        else if (events.action == 1)
            pushBranch(m_session, b);
        else if (events.action == 2)
            toggleRefs(history, localRefs[index], history.refStoredVisible(full));
        branchMenu(b, localRefs);
        if (expandable && expand.open)
            drawRemoteChildren(m_session, *m_snapshot, history, b, branchRemoteRefs, p.remoteText,
                selection);
        ImGui::PopID();
    }, &localGroupRefs);

    // Kept commits (a detached HEAD's commits no branch reaches) between the local and the remote branches.
    std::vector<const core::KeptInfo*> kept;
    for (const auto& k : m_snapshot->kept)
        if (filter.matches({k.id.hex(), k.summary}))
            kept.push_back(&k);
    if (!kept.empty()) {
        ImGui::PushID("detached_group");
        std::vector<std::string> listed;
        for (const auto* k : kept)
            listed.push_back(gg::keep::refName(k->id.hex()));
        bool nodeOpen;
        const RefsState state = refsState(history, listed);
        {
            const SectionHeaderColors neutral;
            const bool hidden = state.none;
            if (hidden)
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(ImGuiCol_TextDisabled));
            nodeOpen = treeNode("Detached", !kept.empty(), TreeDefaultOpen | TreeAllowOverlap);
            if (hidden)
                ImGui::PopStyleColor();
        }
        groupVisibilityButton(history, listed, state.all);
        if (nodeOpen) {
            for (const auto* k : kept) {
                const TreeLeaf place = treeLeafBegin();
                const std::string hex = k->id.hex();
                const std::string full = gg::keep::refName(hex);
                const bool current = m_snapshot->headDetached && m_snapshot->head == k->id;
                const std::string shortId = k->id.shortHex(kShortIdLength);
                std::string label = shortId + "  " + k->summary;
                for (const auto& w : m_snapshot->worktrees)
                    if (!w.isCurrent && w.branch.empty() && w.head == k->id)
                        label += "  [" + w.name + "]";
                ImGui::PushOverrideID(windowId);
                ImGui::PushID("detached_group");
                const RowAction acts[] = {
                    {ICON_MS_SWAP_HORIZ, "act_checkout", "Check out", free && !current, !current},
                    {ICON_MS_ADD, "act_branch", "Create branch here...", free},
                    visibilityAction(history.refStoredVisible(full)),
                };
                const RowEvents events = visibilityRow("detached_" + hex, label, history.refVisible(full), current,
                    current ? p.branchCurrentText : ImGui::GetColorU32(ImGuiCol_Text), true, acts,
                    {kIdPrefixLength, kShortIdLength});
                const std::vector<std::string> fullRefs{full};
                if (events.toggle)
                    toggleRefs(history, fullRefs, history.refStoredVisible(full));
                // Double-click checks the commit out.
                if ((events.doubleClicked && free && !current) || events.action == 0)
                    m_session.actions().checkout(hex, true);
                else if (events.action == 1)
                    m_session.showCreateBranchDialog(hex);
                else if (events.action == 2)
                    toggleRefs(history, fullRefs, history.refStoredVisible(full));
                keptMenu(*k, current, idSlotAt(events.labelLeft, shortId, kIdPrefixLength));
                ImGui::PopID();
                ImGui::PopID();
                treeLeafEnd(place);
            }
            treeNodeEnd();
        }
        ImGui::PopID();
    }

    // Remote-tracking branches under their remote.
    for (const auto& [remote, remoteTree] : m_rows.remoteTrees) {
        ImGui::PushID(("remote_group_" + remote).c_str());
        const core::RemoteInfo* info = nullptr;
        for (const auto& r : m_snapshot->remotes)
            if (r.name == remote)
                info = &r;
        const GroupRefs remoteGroupRefs{history, [&](size_t index) {
            return std::vector<std::string>{"refs/remotes/" + m_snapshot->remoteBranches[index].name};
        }, RefKind::RemoteBranch, [&](size_t index) { return m_snapshot->remoteBranches[index].name; }, &m_session, nullptr,
            m_snapshot->remoteBranches.size() <= kClipRows ? std::function<bool(size_t)>() : [&](size_t index) {
                selection.add(RefKind::RemoteBranch, m_snapshot->remoteBranches[index].name);
                return true;
            }};
        std::vector<std::string>& listed = m_rows.remoteRefs[remote];
        if (listed.empty())
            collectRefs(remoteTree, remoteGroupRefs, listed);
        // A filter opens the node that has matches. The state of the user comes back when the filter is cleared.
        const auto before = m_remoteOpenBeforeFilter.find(remote);
        if (filtering && before == m_remoteOpenBeforeFilter.end()) {
            m_remoteOpenBeforeFilter[remote] = ImGui::GetStateStorage()->GetInt(ImGui::GetID(remote.c_str()), 0) != 0;
            treeSetNextOpen(true);
        } else if (!filtering && before != m_remoteOpenBeforeFilter.end()) {
            treeSetNextOpen(before->second);
            m_remoteOpenBeforeFilter.erase(before);
        }
        bool nodeOpen;
        const RefsState state = refsState(history, listed);
        {
            const SectionHeaderColors neutral;
            const bool hidden = state.none;
            if (hidden)
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(ImGuiCol_TextDisabled));
            nodeOpen = treeNode(remote.c_str(), !remoteTree.empty(), TreeAllowOverlap);
            if (hidden)
                ImGui::PopStyleColor();
        }
        groupVisibilityButton(history, listed, state.all);
        // The remote has the Remotes panel's menu; the node of a remote that is not in the list has none.
        if (info && beginContextMenu("##remote_menu")) {
            remoteMenuItems(m_session, *info);
            ImGui::EndPopup();
        }
        if (nodeOpen) {
            drawTree(remoteTree, "remote:" + remote + "/", filtering, [&](size_t index, const std::string& shortName) {
                const auto& r = m_snapshot->remoteBranches[index];
                const std::string full = "refs/remotes/" + r.name;
                // Rows keep the IDs they had before groups: <window>/remote_group_<remote>/<remote>/...
                ImGui::PushOverrideID(windowId);
                ImGui::PushID(("remote_group_" + remote).c_str());
                ImGui::PushID(remote.c_str());
                const bool hasLocal = m_snapshot->findBranch(r.name.substr(std::min(r.name.size(), r.remote.size() + 1))) != nullptr;
                const RowAction acts[] = {{ICON_MS_SWAP_HORIZ, "act_checkout", hasLocal ? "Check out" : "Check out...", free},
                    visibilityAction(history.refStoredVisible(full))};
                const BranchLabelParts parts{shortName, {}, {}, {}};
                const RowEvents events = visibilityRow("rbranch_" + r.name, shortName,
                    history.refVisible(full), false, p.remoteText, false, acts, {}, &parts, nullptr, true,
                    selection.add(RefKind::RemoteBranch, r.name));
                selection.click(events.clicked, RefKind::RemoteBranch, r.name);
                if (events.elided && itemHoveredForTooltip())
                    tooltip("%s", r.name.c_str());
                const std::vector<std::string> fullRefs{full};
                if (events.toggle)
                    toggleRefs(history, fullRefs, history.refStoredVisible(full));
                if (events.action == 0)
                    checkoutRemoteBranch(m_session, *m_snapshot, r);
                else if (events.action == 1)
                    toggleRefs(history, fullRefs, history.refStoredVisible(full));
                remoteBranchMenu(r);
                ImGui::PopID();
                ImGui::PopID();
                ImGui::PopID();
            }, &remoteGroupRefs);
            treeNodeEnd();
        }
        ImGui::PopID();
    }
    // A remote that left the list while the filter was active has no state to put back.
    if (!filtering)
        m_remoteOpenBeforeFilter.clear();
    m_selection.drawn.swap(selection.drawn);
    endList();
    ImGui::End();
}

// ---- Tags ---------------------------------------------------------------------------------------

// Delete items in a tag's menu: Forget local, then Delete remote on each remote that has it
// when a remote has it too. A remote whose tags are still being read or could not be read is offered
// with a note (the tag may be there).
static void tagDeleteItems(Session& session, const core::Snapshot& snap, const std::string& name)
{
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    const auto& remoteTags = session.remoteTags();
    std::vector<std::string> remotes; // menu labels, the remote's name first
    std::vector<std::string> names;
    for (const auto& r : snap.remotes) {
        auto it = remoteTags.find(r.name);
        if (it == remoteTags.end()) {
            remotes.push_back(r.name + " (checking...)");
            names.push_back(r.name);
        } else if (!it->second.ok) {
            remotes.push_back(r.name + " (not checked)");
            names.push_back(r.name);
        } else if (it->second.tags.count(name)) {
            remotes.push_back(r.name);
            names.push_back(r.name);
        }
    }
    if (menuItem(ICON_MS_DELETE, "Forget local", nullptr, false, free))
        session.showDeleteTagsDialog({name}, "");
    for (size_t i = 0; i < remotes.size(); ++i)
        if (menuItem(ICON_MS_DELETE, ("Delete remote on " + remotes[i]).c_str(), nullptr, false, free))
            session.showDeleteTagsDialog({name}, names[i]);
}

// The menu of a selection of two or more tag rows (the clicked row is in it): show or hide the tags in History,
// and delete them locally or on a remote. Returns false when the selection has no such menu. The caller ends the popup.
static bool tagMultiMenu(Session& session, const core::Snapshot& snap, const RefSelection& sel, const std::string& clicked)
{
    if (sel.kind != RefKind::Tag || sel.names.size() < 2 || !sel.names.count(clicked))
        return false;
    // The selected tags in the order of the rows, once each.
    std::vector<std::string> names;
    std::vector<std::string> selectedRefs;
    std::unordered_set<std::string_view> seen;
    std::unordered_set<std::string_view> snapTags;
    for (const auto& t : snap.tags)
        snapTags.insert(t.name);
    for (const auto& row : sel.drawn) {
        if (row.first != RefKind::Tag || !sel.names.count(row.second) || !seen.insert(row.second).second)
            continue;
        names.push_back(row.second);
        // A tag that is not in the snapshot has no ref that History shows.
        if (snapTags.count(row.second))
            selectedRefs.push_back("refs/tags/" + row.second);
    }
    auto& history = session.history();
    visibilityMenuItem(history, selectedRefs, refsState(history, selectedRefs).all);
    ImGui::Separator();
    tagsDeleteMenu(session, snap, names);
    return true;
}

// The Tags panel's menu for a tag; also on the tag's badge in History.
void tagMenuItems(Session& session, const core::Snapshot& snap, const core::TagInfo& t)
{
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    if (menuItem(ICON_MS_MY_LOCATION, "Reveal"))
        session.revealCommit(t.target);
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy name"))
        ImGui::SetClipboardText(t.name.c_str());
    ImGui::Separator();
    tagDeleteItems(session, snap, t.name);
    if (beginMenu(ICON_MS_UPLOAD, "Push tag", free && !snap.remotes.empty())) {
        for (const auto& r : snap.remotes)
            if (menuItem(ICON_MS_UPLOAD, r.name.c_str()))
                actions.pushTag(r.name, t.name);
        ImGui::EndMenu();
    }
}

void TagsPanel::draw(bool* open)
{
    if (!drawRefListHeader(open, panel::Tags, ICON_MS_ADD "###create_tag", "Create tag at HEAD...", m_session, m_selection, [&] { m_session.showCreateTagDialog(m_snapshot->head.hex()); }))
        return;
    auto& history = m_session.history();
    SelectionFrame selection{m_selection, {}};
    selection.drawn.reserve(m_selection.drawn.size());
    // Show all / Hide all: every tag in History.
    const auto all = [&] {
        std::vector<std::string> refs;
        for (const auto& t : m_snapshot->tags)
            refs.push_back("refs/tags/" + t.name);
        return refs;
    };
    // The menu of both buttons: what to do with a tag that appears later (after a fetch, say).
    auto newTagMenu = [&](const char* id) {
        if (!beginContextMenu(id))
            return;
        bool& hideNew = m_session.app().settings().data().tagsHideNew;
        if (menuItem(ICON_MS_VISIBILITY, "Show new tags", nullptr, !hideNew) && hideNew) {
            hideNew = false;
            Settings::markViewDirty();
        }
        if (menuItem(ICON_MS_VISIBILITY_OFF, "Hide new tags", nullptr, hideNew) && !hideNew) {
            hideNew = true;
            Settings::markViewDirty();
        }
        ImGui::EndPopup();
    };
    sameLineIfFits(ImGui::GetFrameHeight());
    if (ImGui::Button(ICON_MS_VISIBILITY "###show_all_tags"))
        history.setRefsVisible(all(), true);
    if (itemHoveredForTooltip())
        tooltip("Show all tags in History (right-click: new tags)");
    newTagMenu("##show_all_menu");
    sameLineIfFits(ImGui::GetFrameHeight());
    if (ImGui::Button(ICON_MS_VISIBILITY_OFF "###hide_all_tags"))
        history.setRefsVisible(all(), false);
    if (itemHoveredForTooltip())
        tooltip("Hide all tags in History (right-click: new tags)");
    newTagMenu("##hide_all_menu");
    sameLineIfFits(ImGui::GetFontSize() * 6);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##tag_filter", ICON_MS_SEARCH " Filter", &m_filter.text);
    if (itemHoveredForTooltip())
        tooltip("Comma separates terms. All terms must match. A leading - excludes a term. Use \\ before , or - to match it as text.");
    const FilterExpr& filter = m_filter.expr();
    const bool filtering = !filter.empty();
    // A row has its ID directly under the window ("tag_<name>") in each folder.
    const ImGuiID windowId = ImGui::GetCurrentWindow()->ID;
    // Only the list scrolls: the controls above stay put.
    beginList();
    // The menus offer Delete on the remotes that have the tag: read them while this panel is shown.
    m_session.requestRemoteTagsIfStale();
    // The rows depend on the snapshot (onSnapshot drops the cache) and the filter text only.
    if (!m_rows.valid || m_rows.filter != m_filter.text) {
        ++m_rows.rebuilds;
        m_rows.valid = true;
        m_rows.filter = m_filter.text;
        std::vector<std::pair<size_t, std::string>> localTags;
        for (size_t i = 0; i < m_snapshot->tags.size(); ++i)
            if (filter.matches(m_snapshot->tags[i].name))
                localTags.push_back({i, m_snapshot->tags[i].name});
        m_rows.tree = buildTree(localTags);
    }
    // A folder row acts on the tags below it. Its menu has the same items as the menu of a selection of tags.
    const GroupRefs tagGroupRefs{history, [&](size_t index) { return std::vector<std::string>{"refs/tags/" + m_snapshot->tags[index].name}; },
        RefKind::Tag, [&](size_t index) { return m_snapshot->tags[index].name; }, &m_session, m_snapshot.get(),
        m_snapshot->tags.size() <= kClipRows ? std::function<bool(size_t)>() : [&](size_t index) {
            selection.add(RefKind::Tag, m_snapshot->tags[index].name);
            return true;
        }};
    drawTree(m_rows.tree, "tag:", filtering, [&](size_t index, const std::string& shortName) {
        const auto& t = m_snapshot->tags[index];
        const std::string full = "refs/tags/" + t.name;
        ImGui::PushOverrideID(windowId);
        // The hover button does what the menu's Reveal does.
        const RowAction acts[] = {
            {ICON_MS_MY_LOCATION, "act_reveal", "Reveal"},
            visibilityAction(history.refStoredVisible(full)),
        };
        const RowEvents events = visibilityRow("tag_" + t.name, shortName, history.refVisible(full), false,
            theme().palette().tagText, false, acts, {}, nullptr, nullptr, true, selection.add(RefKind::Tag, t.name));
        selection.click(events.clicked, RefKind::Tag, t.name);
        const std::vector<std::string> fullRefs{full};
        if (events.toggle)
            toggleRefs(history, fullRefs, history.refStoredVisible(full));
        if (events.action == 0)
            m_session.revealCommit(t.target);
        else if (events.action == 1)
            toggleRefs(history, fullRefs, history.refStoredVisible(full));
        if (t.annotated && itemHoveredForTooltip() && !t.message.empty() && beginTooltip()) {
            // The full name when a folder cuts it, then the message (it can run to several paragraphs),
            // wrapped and cut after the line limit.
            if (shortName != t.name)
                ImGui::TextUnformatted(t.name.c_str());
            tooltipText(t.message);
            ImGui::EndTooltip();
        } else if (shortName != t.name && itemHoveredForTooltip()) {
            tooltip("%s", t.name.c_str());
        }
        if (beginContextMenu(("##tag_menu_" + rowId(t.name)).c_str())) {
            if (!tagMultiMenu(m_session, *m_snapshot, m_selection, t.name)) {
                tagMenuItems(m_session, *m_snapshot, t);
            }
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }, &tagGroupRefs);
    m_selection.drawn.swap(selection.drawn);
    endList();
    ImGui::End();
}

// ---- Repositories -------------------------------------------------------------------------------

// A tree node with the look of a selected row: the selection colours of selectable(). The marker opens
// it, so a click or a double-click on the label does not toggle it (the keyboard does: Enter or Space
// on the focused node, and the arrow keys, as on any tree node). `detail` follows the label, dimmed.
static bool selectableTreeNode(const char* label, const std::string& detail, bool selected, bool allowOverlap = false)
{
    if (selected) {
        const Palette& p = theme().palette();
        ImGui::PushStyleColor(ImGuiCol_Header, p.selection);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, p.selectionHovered);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, p.selectionHovered);
    }
    const bool open = treeNode(label, true,
        TreeToggleOnMarker | (selected ? TreeSelected : 0) | (allowOverlap ? TreeAllowOverlap : 0));
    if (selected)
        ImGui::PopStyleColor(3);
    if (!detail.empty() && ImGui::IsItemVisible()) {
        // Where treeNode puts its text: after the marker slot, in the item's line.
        const ImVec2 min = ImGui::GetItemRectMin();
        const float x = min.x + treeLabelOffset() + ImGui::CalcTextSize(label, ImGui::FindRenderedTextEnd(label)).x;
        const std::string text = "  " + detail;
        drawDimRange(ImVec2(x, min.y + (ImGui::GetItemRectSize().y - ImGui::GetTextLineHeight()) * 0.5f), text.c_str(), text.c_str() + text.size(), 0, text.size());
    }
    return open;
}

// The double-click on a row opens `path` in this window. With Shift it opens a new window (GG-35): the new
// ggui focuses the window that shows the path already. Call right after the row's item. `canOpenNew` is false
// for a path that does not exist: Shift+double-click then does nothing.
static void rowDoubleClickOpen(Session& session, const std::string& path, bool canOpen, std::string& toOpen, bool canOpenNew = true)
{
    if (!canOpen || !ImGui::IsItemHovered() || !ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
        return;
    if (ImGui::GetIO().KeyShift) {
        if (canOpenNew)
            session.actions().openInNewWindow(path);
    } else
        toOpen = path;
}

// A group is a tree node, open by default; a repository is a row. `toOpen` gets the path of the one
// double-clicked. Both ids come from the group path or the label ('/' becomes ':'); equal labels
// among siblings get a "#n" suffix. The row of the open repository (for a linked worktree: of its main
// repository, GG-15; a worktree entry in the list is a node like any other repository) is a node, closed by default, with
// its worktrees below it when it has more than the main one. Every usable repository is a node (GG-15): a
// listed one has the worktrees of its summary, and its expansion is empty when it has none. Its
// submodules follow the worktrees (GG-50). A repository row is a drag source and a
// group node a drop target (repoDropTarget): the drop puts the repository in the group.
void RepositoriesPanel::drawNodes(const std::vector<RepoNode>& nodes, std::string& toOpen)
{
    std::map<std::string, int> seen;
    for (const auto& node : nodes) {
        if (node.isGroup()) {
            bool open;
            {
                const SectionHeaderColors neutral;
                open = treeNode((node.label + "###group_" + rowId(node.group)).c_str(), !node.children.empty(), TreeDefaultOpen);
            }
            repoDropTarget(node.group);
            if (open) {
                drawNodes(node.children, toOpen);
                treeNodeEnd();
            }
            continue;
        }
        const std::string id = rowId(node.label);
        const int n = seen[id]++;
        ImGui::PushID(("repo_" + id + (n ? "#" + std::to_string(n) : std::string())).c_str());
        // The open repository has the text colour of the current branch; the selected look is the selection only.
        const bool isOpen = node.path == m_openPath;
        const auto& snap = m_session.snapshot();
        const core::RepoSummary* info = m_session.app().repoSummary(std::filesystem::path(node.path));
        const std::vector<core::WorktreeInfo>* worktrees = worktreesOf(node.path);
        const bool hasWorktrees = worktrees
            && (worktrees->size() > 1 || (worktrees->size() == 1 && !worktrees->front().isMain));
        const auto* submodules = submodulesOf(node.path);
        const bool hasContent = hasWorktrees || (submodules && !submodules->empty());
        // A repository with no worktrees and no submodules has no children: it is a plain row without a marker.
        const std::string warnPrefix = hasContent ? std::string() : summaryWarnPrefix(info);
        const bool hasChildren = hasContent;
        const bool selected = !m_selectedWorktree && node.path == m_selected;
        const std::string label = node.label + "###row";
        // The detail after the label, dimmed, as in the Recent menu (a group has none).
        bool elided = false;
        const std::string detail = m_session.app().recentDetail(info, elided);
        const std::string rowText = warnPrefix + (detail.empty() ? node.label : node.label + "  " + detail);
        m_rowTexts[node.path] = rowText;
        // The hover button opens the repository in a new window, as a Shift+double-click does (GG-35).
        const RowAction acts[] = {
            {ICON_MS_OPEN_IN_NEW, "act_open_window", "Open in new window", !info || info->exists, !isOpen},
        };
        ImGui::PushStyleColor(ImGuiCol_Text, isOpen ? theme().palette().branchCurrentText : ImGui::GetColorU32(ImGuiCol_Text));
        bool nodeOpen = false;
        TreeLeaf place;
        if (hasChildren) {
            nodeOpen = selectableTreeNode(label.c_str(), detail, selected, true);
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !treeNodeToggled()) {
                m_selected = node.path;
                m_selectedWorktree = false;
            }
        } else {
            place = treeLeafBegin();
            ImGui::SetNextItemAllowOverlap();
            if (selectableTextDimRanges(rowText, "row", {{warnPrefix.size() + node.label.size(), rowText.size()}}, selected,
                    ImGuiSelectableFlags_AllowOverlap, ImVec2(0, 0), warnPrefix.size(), summaryWarnColor())) {
                m_selected = node.path;
                m_selectedWorktree = false;
            }
        }
        ImGui::PopStyleColor();
        if (rowActions(acts, selected) == 0)
            m_session.actions().openInNewWindow(node.path);
        // Drag the repository onto a group: the payload is its path, the preview its label.
        if (beginOpaqueDragSource()) {
            m_dragLabel = node.label;
            ImGui::SetDragDropPayload("GG_REPO", node.path.data(), node.path.size());
            ImGui::TextUnformatted(node.label.c_str());
            ImGui::EndDragDropSource();
        }
        rowDoubleClickOpen(m_session, node.path, !isOpen, toOpen, !info || info->exists);
        if (tooltipAllowed() && itemHoveredForTooltip()) {
            std::string text = elided ? node.path + summaryNamesText(*info) : node.path;
            if (!warnPrefix.empty())
                text += "\n" + summaryWarningText(*info) + "\nThe context menu has \"Remove from list\".";
            tooltip("%s", text.c_str());
        }
        // `node` is part of the tree copy that draw made, so removing the entry from the settings keeps the loop valid.
        if (beginContextMenu("##repo_menu")) {
            if (isOpen)
                disabledMenuItem(ICON_MS_FOLDER_OPEN, "Open", "This window shows this repository");
            else if (menuItem(ICON_MS_FOLDER_OPEN, "Open"))
                toOpen = node.path;
            if (menuItem(ICON_MS_DRIVE_FILE_RENAME_OUTLINE, "Set alias..."))
                m_session.showSetAliasDialog(node.path);
            // The command runs in the repository of the window, so only its row has the items.
            // The rules of Add worktree are those of "Add..." in the Worktrees panel.
            const char* worktreeReason = !isOpen ? "Open this repository first"
                : (snap && snap->headUnborn)     ? "HEAD has no commit yet"
                : !m_session.actions().busy().empty() ? "Another action is running"
                                                      : nullptr;
            if (worktreeReason)
                disabledMenuItem(ICON_MS_ADD, "Add worktree...", worktreeReason);
            else if (menuItem(ICON_MS_ADD, "Add worktree..."))
                m_session.showAddWorktreeDialog();
            const char* addReason = !isOpen ? "Open this repository first"
                : (snap && snap->bare)       ? "A bare repository has no working tree"
                : !m_session.actions().busy().empty() ? "Another action is running"
                                                      : nullptr;
            if (addReason)
                disabledMenuItem(ICON_MS_ADD, "Add submodule...", addReason);
            else if (menuItem(ICON_MS_ADD, "Add submodule..."))
                m_session.showAddSubmoduleDialog();
            ImGui::Separator();
            if (menuItem(ICON_MS_CONTENT_COPY, "Copy path"))
                ImGui::SetClipboardText(node.path.c_str());
            if (menuItem(ICON_MS_CLOSE, "Remove from list")) {
                m_session.app().settings().removeRepository(node.path);
                // Its worktree rows go with the open repository, so a selected one too.
                if (m_selectedWorktree ? isOpen : m_selected == node.path) {
                    m_selected.clear();
                    m_selectedWorktree = false;
                }
            }
            ImGui::EndPopup();
        }
        if (nodeOpen) {
            // The summary of a closed repository has its worktrees from the start-up read: the App re-reads them (GG-21).
            if (!isOpen && info && info->exists)
                m_session.app().noteExpandedRepository(node.path);
            if (hasWorktrees)
                drawWorktrees(*worktrees, isOpen, toOpen);
            if (submodules)
                drawSubmodules(*submodules, toOpen);
            treeNodeEnd();
        }
        if (!hasChildren)
            treeLeafEnd(place);
        ImGui::PopID();
    }
}

// A drop of a repository on the last item puts it in `group` ("" is the top level). The alias gets the
// new group part; an alias that does not change is not stored, so the settings are not saved.
void RepositoriesPanel::repoDropTarget(const std::string& group)
{
    if (!ImGui::BeginDragDropTarget())
        return;
    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GG_REPO")) {
        const std::string path(static_cast<const char*>(p->Data), static_cast<size_t>(p->DataSize));
        auto& settings = m_session.app().settings();
        std::string alias;
        std::vector<std::string> paths;
        for (const auto& entry : settings.data().repositories) {
            paths.push_back(entry.path);
            if (entry.path == path)
                alias = normalizeAlias(entry.alias);
        }
        // A group that normalizeAlias would change (a prefix group with a space at an end of a name) is no target.
        if (normalizeAlias(group) != group) {
            ImGui::EndDragDropTarget();
            return;
        }
        std::string newAlias = aliasWithGroup(alias, m_dragLabel, group);
        if (alias.empty()) {
            // A repository without an alias is in the group of its deduplication prefix already: a drop on
            // that group changes nothing, a drop on the top level gives it the base name as its alias.
            const auto names = uniqueRecentNames(paths);
            for (size_t i = 0; i < paths.size(); ++i) {
                if (paths[i] != path)
                    continue;
                const std::string own = deduplicationGroup(names[i].prefix);
                if (group == own)
                    newAlias = alias;
                else if (group.empty() && !own.empty())
                    newAlias = normalizeAlias(names[i].base);
            }
        }
        if (newAlias != alias)
            settings.setAlias(path, newAlias);
    }
    ImGui::EndDragDropTarget();
}

// The worktrees of a repository as rows below its node. The current one has the text colour of the
// current branch and a missing one is dimmed. A double-click opens a worktree, not the current or a missing one.
void RepositoriesPanel::drawWorktrees(const std::vector<core::WorktreeInfo>& list, bool own, std::string& toOpen)
{
    // The display names are stored under the key of the repository of the rows. For a closed repository the key
    // comes from its main worktree: the main path is the common directory when bare, else its ".git" child.
    std::string stateKey = own ? m_session.repoStateKey() : std::string();
    if (!own && !list.empty() && list.front().isMain)
        stateKey = repoStateKey(list.front().bare ? list.front().path : list.front().path / ".git");
    for (const auto& w : list) {
        // A missing or prunable worktree has the warning triangle before its name.
        const std::string warnPrefix = warnIconPrefix(w.missing || w.prunable);
        const std::string customName = m_session.app().settings().worktreeName(stateKey, w.name);
        std::string label = warnPrefix + (customName.empty() ? w.name : customName);
        if (w.isMain)
            label += " (main)";
        label += "  ";
        label += w.branch.empty() ? (w.head.isNull() ? std::string("-") : w.head.shortHex(kShortIdLength))
                                  : elideMiddleToWidth(w.branch, ImGui::GetContentRegionAvail().x - textWidth(label));
        const std::string path = w.path.string();
        ImGui::PushID(worktreeRowId(list, w).c_str());
        const ImU32 color = w.isCurrent ? theme().palette().branchCurrentText
                                        : ImGui::GetColorU32(w.missing ? ImGuiCol_TextDisabled : ImGuiCol_Text);
        const TreeLeaf place = treeLeafBegin();
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        const RowAction acts[] = {{ICON_MS_OPEN_IN_NEW, "act_open_window", "Open in new window", !w.missing, !w.isCurrent}};
        ImGui::SetNextItemAllowOverlap();
        if (selectableTextDimRanges(label, "row", {}, m_selectedWorktree && path == m_selected, ImGuiSelectableFlags_AllowOverlap,
                ImVec2(0, 0), warnPrefix.size(), summaryWarnColor())) {
            m_selected = path;
            m_selectedWorktree = true;
        }
        ImGui::PopStyleColor();
        if (rowActions(acts, m_selectedWorktree && path == m_selected) == 0)
            m_session.actions().openInNewWindow(path);
        if (!w.isCurrent && !w.missing)
            m_openableWorktrees.insert(path);
        rowDoubleClickOpen(m_session, path, !w.isCurrent && !w.missing, toOpen);
        if (tooltipAllowed() && itemHoveredForTooltip())
            tooltip("%s", (customName.empty() ? path : path + "\nId: " + w.name).c_str());
        if (beginContextMenu("##worktree_menu")) {
            repositoryWorktreeMenuItems(m_session, own, w);
            ImGui::EndPopup();
        }
        treeLeafEnd(place);
        ImGui::PopID();
    }
}

const std::vector<core::WorktreeInfo>* RepositoriesPanel::worktreesOf(const std::string& path) const
{
    // `path` is a list key already: no file system call in the draw loop.
    if (path == m_openPath) {
        const auto& snap = m_session.snapshot();
        return snap ? &snap->worktrees : nullptr;
    }
    const core::RepoSummary* info = m_session.app().repoSummary(std::filesystem::path(path));
    return info ? &info->worktrees : nullptr;
}

const std::vector<core::SubmoduleInfo>* RepositoriesPanel::submodulesOf(const std::string& path) const
{
    // `path` is a list key already: no file system call in the draw loop.
    const auto& snap = m_session.snapshot();
    if (snap && path == m_sessionPath)
        return &snap->submodules;
    const core::RepoSummary* info = m_session.app().repoSummary(std::filesystem::path(path));
    return info ? &info->submodules : nullptr;
}

// The Submodule section of a submodule row's menu (GG-60). The commands run in the repository of the window, so
// the items of a submodule of another repository in the list are disabled. `sm.path` is below the session path
// when the row belongs to the repository of the window.
void RepositoriesPanel::submoduleMenuItems(const core::SubmoduleInfo& sm)
{
    ImGui::SeparatorText("Submodule");
    auto& actions = m_session.actions();
    const std::filesystem::path rel = sm.path.lexically_relative(m_session.path());
    const bool inSession = !rel.empty() && rel != "." && *rel.begin() != "..";
    const std::string relPath = rel.generic_string();
    const char* busy = actions.busy().empty() ? nullptr : "Another action is running";
    const char* reason = !inSession ? "The submodule belongs to another repository: open it first" : busy;
    const char* needsInit = sm.initialized ? reason : "The submodule is not initialized";
    if (reason || sm.initialized)
        disabledMenuItem(ICON_MS_DOWNLOAD, "Initialize", reason ? reason : "The submodule is initialized");
    else if (menuItem(ICON_MS_DOWNLOAD, "Initialize"))
        actions.submoduleInit(relPath);
    if (needsInit)
        disabledMenuItem(ICON_MS_SYNC, "Update", needsInit);
    else if (menuItem(ICON_MS_SYNC, "Update"))
        actions.submoduleUpdate(relPath);
    if (needsInit)
        disabledMenuItem(ICON_MS_CLOUD_DOWNLOAD, "Update to remote branch", needsInit);
    else if (menuItem(ICON_MS_CLOUD_DOWNLOAD, "Update to remote branch"))
        actions.submoduleUpdateRemote(relPath);
    if (needsInit)
        disabledMenuItem(ICON_MS_LINK, "Sync URL", needsInit);
    else if (menuItem(ICON_MS_LINK, "Sync URL"))
        actions.submoduleSyncUrl(relPath);
    if (reason)
        disabledMenuItem(ICON_MS_DELETE, "Remove submodule...", reason);
    else if (menuItem(ICON_MS_DELETE, "Remove submodule..."))
        m_session.showRemoveSubmoduleDialog(relPath);
}

// The submodules as rows, with the look of the worktree rows. The detail is the branch, else the short id of
// HEAD. The open one has the text colour of the current branch and one that is not initialized is dimmed.
// A missing one (its directory is gone) has the warning triangle and the suffix " (missing)".
// A submodule with submodules is a node. A double-click opens a submodule, not the open one or an
// uninitialized one.
void RepositoriesPanel::drawSubmodules(const std::vector<core::SubmoduleInfo>& list, std::string& toOpen)
{
    for (const auto& sm : list) {
        const std::string path = sm.path.string();
        const bool isSession = sm.key == m_sessionPath;
        const bool canOpen = sm.initialized && !isSession;
        std::string detail = sm.branch.empty() ? (sm.head.isNull() ? std::string("-") : sm.head.shortHex(kShortIdLength)) : sm.branch;
        // The nested submodules: those of the data, else (a listed repository) those of its own summary.
        const std::vector<core::SubmoduleInfo>* inner = sm.children.empty() ? submodulesOf(sm.key) : &sm.children;
        const bool isNode = inner && !inner->empty();
        const bool selected = m_selectedWorktree && path == m_selected;
        ImGui::PushID(("submodule_" + rowId(sm.name)).c_str());
        const ImU32 color = isSession ? theme().palette().branchCurrentText
                                      : ImGui::GetColorU32(sm.initialized ? ImGuiCol_Text : ImGuiCol_TextDisabled);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        // The hover button opens the submodule in a new window, as a Shift+double-click does (GG-35).
        const RowAction acts[] = {{ICON_MS_OPEN_IN_NEW, "act_open_window", "Open in new window", true, canOpen}};
        bool nodeOpen = false;
        TreeLeaf place;
        if (isNode) {
            nodeOpen = selectableTreeNode((sm.name + "###row").c_str(), detail, selected, true);
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !treeNodeToggled()) {
                m_selected = path;
                m_selectedWorktree = true;
            }
        } else {
            // A submodule whose directory is gone, or that has no .gitmodules entry, has the warning triangle before its name.
            const std::string warnPrefix = warnIconPrefix(sm.missing || sm.gitmodulesMissing);
            const std::string label = warnPrefix + sm.name + (sm.missing ? " (missing)" : "") + "  ";
            place = treeLeafBegin();
            detail = elideMiddleToWidth(detail, ImGui::GetContentRegionAvail().x - textWidth(label) - rowActionsReserve(acts));
            ImGui::SetNextItemAllowOverlap();
            if (selectableTextDimRanges(label + detail, "row", {}, selected, ImGuiSelectableFlags_AllowOverlap, ImVec2(0, 0),
                    warnPrefix.size(), summaryWarnColor())) {
                m_selected = path;
                m_selectedWorktree = true;
            }
        }
        ImGui::PopStyleColor();
        if (rowActions(acts, selected) == 0)
            m_session.actions().openInNewWindow(path);
        if (canOpen)
            m_openableSubmodules.insert(path);
        rowDoubleClickOpen(m_session, path, canOpen, toOpen);
        if (tooltipAllowed() && itemHoveredForTooltip()) {
            std::string text = sm.missing ? path + "\nThe directory is gone." : sm.initialized ? path : "Not initialized";
            if (sm.gitmodulesMissing)
                text += "\nThe .gitmodules file is missing. The index lists this submodule.";
            tooltip("%s", text.c_str());
        }
        if (beginContextMenu("##submodule_menu")) {
            submoduleMenuItems(sm);
            ImGui::EndPopup();
        }
        if (nodeOpen) {
            drawSubmodules(*inner, toOpen);
            treeNodeEnd();
        }
        if (!isNode)
            treeLeafEnd(place);
        ImGui::PopID();
    }
}

void RepositoriesPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Repositories, open)) {
        ImGui::End();
        return;
    }
    // The repository list entry of the window: the main repository when it shows a linked worktree (GG-15), so
    // the row of the main repository is the open one, with the worktrees below it.
    const std::string sessionPath = normalizeRepoPath(m_session.path().string());
    m_openPath = m_session.repositoryListPath();
    if (m_openPath.empty())
        m_openPath = sessionPath; // before the first snapshot
    m_rowTexts.clear();
    m_openableSubmodules.clear();
    m_openableWorktrees.clear();
    m_sessionPath = sessionPath;
    const auto& entries = m_session.app().settings().data().repositories;
    if (!m_treeValid || !std::equal(entries.begin(), entries.end(), m_treeEntries.begin(), m_treeEntries.end(),
            [](const RepoEntry& a, const RepoEntry& b) { return a.path == b.path && a.alias == b.alias; })) {
        m_treeEntries = entries;
        m_tree = buildRepoTree(entries);
        m_treeValid = true;
    }
    const auto& tree = m_tree;
    std::string toOpen;
    beginList();
    drawNodes(tree, toOpen);
    // The empty area below the rows is the top level as a drop target: a repository dropped here leaves its group (without an alias and in a group of its folder prefix, it gets its base name as alias).
    ImGui::InvisibleButton("###top_level", ImVec2(-FLT_MIN, std::max(ImGui::GetContentRegionAvail().y, ImGui::GetFrameHeight())));
    repoDropTarget(std::string());
    endList();
    if (!m_selected.empty() && ImGui::Shortcut(ImGuiKey_Enter, ImGuiInputFlags_RouteFocused)) {
        if (!m_selectedWorktree) {
            if (m_selected != m_openPath)
                toOpen = m_selected;
        } else if (m_openableSubmodules.count(m_selected)) {
            toOpen = m_selected; // an initialized submodule that is not open, as with a double-click
        } else if (m_openableWorktrees.count(m_selected)) {
            toOpen = m_selected; // not the current worktree and not a missing one, as with a double-click
        }
    }
    // Not the one the session shows: opening it again would replace the session and cancel its work. The
    // comparison is with the session path, not m_openPath: the main worktree row of a linked worktree opens
    // the main worktree, which is m_openPath. The open repository row sets no toOpen.
    if (!toOpen.empty() && normalizeRepoPath(toOpen) != sessionPath)
        m_session.app().openRepository(toOpen);
    ImGui::End();
}

// ---- Worktrees ----------------------------------------------------------------------------------

// The reason for a disabled session item on a worktree of another repository.
static const char* const kOtherRepoReason = "Open this repository first";

// The items of the menu of a worktree. `own` is true when the worktree belongs to the open repository.
// Session items are disabled for another repository: Reveal HEAD, Add, Remove, Lock, Unlock, Rename, Prune, Repair.
// The items that need only the path work for every worktree.
static void worktreeMenuImpl(Session& session, bool own, bool headUnborn, const core::WorktreeInfo& w)
{
    const bool free = session.actions().busy().empty();
    const bool canAdd = free && !headUnborn;
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy name"))
        ImGui::SetClipboardText(w.name.c_str());
    if (menuItem(ICON_MS_CONTENT_COPY, "Copy path"))
        ImGui::SetClipboardText(w.path.string().c_str());
    if (!own)
        disabledMenuItem(ICON_MS_MY_LOCATION, "Reveal HEAD", kOtherRepoReason);
    else if (menuItem(ICON_MS_MY_LOCATION, "Reveal HEAD", nullptr, false, !w.head.isNull()))
        session.revealCommit(w.head);
    if (menuItem(ICON_MS_FOLDER, "Open directory", nullptr, false, !w.missing))
        openInFileManager(w.path);
    ImGui::Separator();
    const std::string path = w.path.string();
    if (w.isCurrent)
        disabledMenuItem(ICON_MS_FOLDER_OPEN, "Open here", "This window shows this worktree");
    else if (w.missing)
        disabledMenuItem(ICON_MS_FOLDER_OPEN, "Open here", "Its directory is gone");
    else if (menuItem(ICON_MS_FOLDER_OPEN, "Open here"))
        session.app().openRepository(w.path);
    if (w.missing)
        disabledMenuItem(ICON_MS_OPEN_IN_NEW, "Open in new window", "Its directory is gone");
    else if (menuItem(ICON_MS_OPEN_IN_NEW, "Open in new window"))
        session.actions().openInNewWindow(path);
    ImGui::Separator();
    if (!own)
        disabledMenuItem(ICON_MS_ADD, "Add...", kOtherRepoReason);
    else if (menuItem(ICON_MS_ADD, "Add...", nullptr, false, canAdd))
        session.showAddWorktreeDialog();
    if (!own)
        disabledMenuItem(ICON_MS_DELETE, "Remove...", kOtherRepoReason);
    else if (w.isMain)
        disabledMenuItem(ICON_MS_DELETE, "Remove...", "The main worktree cannot be removed");
    else if (w.isCurrent)
        disabledMenuItem(ICON_MS_DELETE, "Remove...", "This window shows this worktree: open another one first");
    else if (menuItem(ICON_MS_DELETE, "Remove...", nullptr, false, free))
        session.showRemoveWorktreeDialog(w);
    if (!own)
        disabledMenuItem(w.locked ? ICON_MS_LOCK_OPEN : ICON_MS_LOCK, w.locked ? "Unlock" : "Lock...", kOtherRepoReason);
    else if (w.isMain)
        disabledMenuItem(ICON_MS_LOCK, "Lock...", "The main worktree cannot be locked");
    else if (w.locked ? menuItem(ICON_MS_LOCK_OPEN, "Unlock", nullptr, false, free) : menuItem(ICON_MS_LOCK, "Lock...", nullptr, false, free)) {
        if (w.locked)
            session.actions().unlockWorktree(path);
        else
            session.showLockWorktreeDialog(w);
    }
    if (!own)
        disabledMenuItem(ICON_MS_EDIT, "Rename...", kOtherRepoReason);
    else if (w.bare)
        disabledMenuItem(ICON_MS_EDIT, "Rename...", "The bare entry has no worktree to name");
    else if (menuItem(ICON_MS_EDIT, "Rename..."))
        session.showRenameWorktreeDialog(w);
    if (!own)
        disabledMenuItem(ICON_MS_DELETE_SWEEP, "Prune...", kOtherRepoReason);
    else if (menuItem(ICON_MS_DELETE_SWEEP, "Prune...", nullptr, false, free))
        session.showPruneWorktreesDialog();
    if (!own)
        disabledMenuItem(ICON_MS_HANDYMAN, "Repair...", kOtherRepoReason);
    else if (menuItem(ICON_MS_HANDYMAN, "Repair...", nullptr, false, free))
        session.showRepairWorktreeDialog(w);
}

// The Worktrees panel's menu for a worktree; also on a worktree badge in History.
void worktreeMenuItems(Session& session, const core::Snapshot& snap, const core::WorktreeInfo& w)
{
    worktreeMenuImpl(session, true, snap.headUnborn, w);
}

// The same menu on a worktree row of the Repositories panel. `own`: the row belongs to the open repository.
void repositoryWorktreeMenuItems(Session& session, bool own, const core::WorktreeInfo& w)
{
    const auto& snap = session.snapshot();
    worktreeMenuImpl(session, own, snap && snap->headUnborn, w);
}

void WorktreesPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Worktrees, open)) {
        ImGui::End();
        return;
    }
    const auto snap = m_session.snapshot();
    const bool free = m_session.actions().busy().empty();
    const bool canAdd = free && !snap->headUnborn;
    ImGui::BeginDisabled(!canAdd);
    if (ImGui::Button(ICON_MS_ADD "###add_worktree"))
        m_session.showAddWorktreeDialog();
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip(snap->headUnborn ? "Add worktree... (HEAD has no commit yet)" : "Add worktree...");
    // Only the list scrolls: the controls above stay put.
    beginList();
    for (const auto& w : snap->worktrees) {
        // A missing or prunable worktree has the warning triangle before its name.
        const std::string warnPrefix = warnIconPrefix(w.missing || w.prunable);
        const std::string customName = m_session.worktreeCustomName(w);
        std::string label = warnPrefix + (customName.empty() ? w.name : customName);
        if (w.isMain)
            label += " (main)";
        if (w.bare)
            label += " (bare)";
        if (w.locked)
            label += " " ICON_MS_LOCK;
        if (w.missing)
            label += " (missing)";
        if (w.prunable)
            label += " (prunable)";
        label += "  ";
        // A detached HEAD's ID is drawn split into its highlighted prefix and the dimmed rest.
        size_t dimFrom = 0, dimTo = 0;
        if (w.branch.empty() && !w.head.isNull()) {
            dimFrom = label.size() + kIdPrefixLength;
            dimTo = label.size() + kShortIdLength;
        }
        // The hover buttons do what the menu's Open here, Open in new window and Open directory do (Open here: not
        // for the current one).
        const RowAction acts[] = {
            {ICON_MS_FOLDER_OPEN, "act_open_here", "Open here", !w.missing, !w.isCurrent},
            {ICON_MS_OPEN_IN_NEW, "act_open_window", "Open in new window", !w.missing},
            {ICON_MS_FOLDER, "act_open_dir", "Open directory", !w.missing},
        };
        label += w.branch.empty() ? (w.head.isNull() ? std::string("-") : w.head.shortHex(kShortIdLength))
                                  : elideMiddleToWidth(w.branch,
                                      ImGui::GetContentRegionAvail().x - textWidth(label) - rowActionsReserve(acts));
        ImGui::PushID(worktreeRowId(snap->worktrees, w).c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetColorU32(w.missing ? ImGuiCol_TextDisabled : ImGuiCol_Text));
        ImGui::SetNextItemAllowOverlap();
        selectableTextDimRanges(label, "row", {{dimFrom, dimTo}}, w.isCurrent, ImGuiSelectableFlags_AllowOverlap, ImVec2(0, 0),
            warnPrefix.size(), summaryWarnColor());
        ImGui::PopStyleColor();
        const int action = rowActions(acts, w.isCurrent);
        if (action == 0)
            m_session.app().openRepository(w.path);
        else if (action == 1)
            m_session.actions().openInNewWindow(w.path.string());
        else if (action == 2)
            openInFileManager(w.path);
        // A double-click opens the worktree here, with Shift in a new window; not the current one, not a missing one.
        std::string toOpen;
        rowDoubleClickOpen(m_session, w.path.string(), !w.isCurrent && !w.missing, toOpen);
        if (!toOpen.empty())
            m_session.app().openRepository(w.path);
        if (tooltipAllowed() && itemHoveredForTooltip()) {
            tooltip("%s%s", cachedTooltipText(ImGui::GetItemID(), snap->generation, [&] {
                std::string text = w.path.string();
                if (w.isCurrent)
                    text += "\nShown in this window";
                if (w.locked)
                    text += "\nLocked" + (w.lockReason.empty() ? std::string() : ": " + w.lockReason)
                        + " (git does not prune, move or remove it)";
                if (w.missing)
                    text += w.locked ? "\nMissing: its directory is gone (kept while locked; Repair if it was moved)"
                                     : "\nMissing: its directory is gone. Prune removes its records; Repair reconnects it "
                                       "if it was moved";
                return text;
            }).c_str(),
                // Outside the cache: a rename does not change the snapshot.
                customName.empty() ? "" : ("\nId: " + w.name).c_str());
        }
        if (beginContextMenu("##worktree_menu")) {
            worktreeMenuItems(m_session, *snap, w);
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    endList();
    ImGui::End();
}

// ---- Remotes ------------------------------------------------------------------------------------

void RemotesPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Remotes, open)) {
        ImGui::End();
        return;
    }
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    const auto snap = m_session.snapshot();
    ImGui::BeginDisabled(!free);
    if (ImGui::Button(ICON_MS_ADD "###add_remote"))
        m_session.showAddRemoteDialog();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Add remote...");
    sameLineIfFits(buttonWidth(ICON_MS_DOWNLOAD, "Fetch all"));
    if (button(ICON_MS_DOWNLOAD, "Fetch all##fetch_all") && !snap->remotes.empty())
        actions.fetch("", false, false);
    ImGui::EndDisabled();
    // Only the list scrolls: the controls above stay put.
    beginList();
    for (const auto& r : snap->remotes) {
        ImGui::PushID(("remote_" + r.name).c_str());
        // "name@host" with the "@host" (and the prune note) dimmed; a local remote shows just its name.
        const std::string host = remoteHost(r.url);
        std::string label = r.name;
        const size_t dimBegin = label.size();
        if (!host.empty())
            label += "@" + host;
        if (r.pruneOnFetch)
            label += "  (prune)";
        ImGui::SetNextItemAllowOverlap();
        selectableTextDimRange(label, "row", dimBegin, label.size(), false, ImGuiSelectableFlags_AllowOverlap);
        // The hover button does what the menu's Fetch does.
        const RowAction acts[] = {
            {ICON_MS_DOWNLOAD, "act_fetch", "Fetch", free},
        };
        const int action = rowActions(acts);
        if (action == 0)
            actions.fetch(r.name, false, false);
        if (tooltipAllowed() && itemHoveredForTooltip()) {
            tooltip("%s", cachedTooltipText(ImGui::GetItemID(), snap->generation, [&] {
                const std::string fetch = hidePassword(r.url);
                const std::string push = r.pushUrl.empty() ? fetch : hidePassword(r.pushUrl);
                std::string text = push == fetch ? fetch : "Fetch: " + fetch + "\nPush: " + push;
                if (r.pruneOnFetch)
                    text += "\nPrunes on fetch";
                return text;
            }).c_str());
        }
        if (beginContextMenu("##remote_menu")) {
            remoteMenuItems(m_session, r);
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
    if (snap->remotes.empty())
        ImGui::TextDisabled("No remotes");
    endList();
    ImGui::End();
}

// ---- Stashes ------------------------------------------------------------------------------------

// The Stashes panel's menu for a stash; also on a stash badge in History.
void stashMenuItems(Session& session, const core::StashInfo& s, const IdSlot& baseSlot)
{
    auto& actions = session.actions();
    const bool free = actions.busy().empty();
    if (menuItem(ICON_MS_UNARCHIVE, "Apply", nullptr, false, free))
        actions.stashApply(s.index, s.commit, false, false);
    if (menuItem(ICON_MS_UNARCHIVE, "Apply (restore index)", nullptr, false, free))
        actions.stashApply(s.index, s.commit, false, true);
    if (menuItem(ICON_MS_ARROW_CIRCLE_UP, "Pop", nullptr, false, free))
        actions.stashApply(s.index, s.commit, true, false);
    if (menuItem(ICON_MS_ARROW_CIRCLE_UP, "Pop (restore index)", nullptr, false, free))
        actions.stashApply(s.index, s.commit, true, true);
    ImGui::Separator();
    if (menuItem(ICON_MS_FORK_RIGHT, "Branch from stash...", nullptr, false, free))
        session.showBranchFromStashDialog(s.index, s.commit);
    if (menuItem(ICON_MS_DRIVE_FILE_RENAME_OUTLINE, "Rename...", "F2", false, free))
        session.showRenameStashDialog(s.index);
    if (menuItem(ICON_MS_DELETE, "Drop...", nullptr, false, free))
        session.showDropStashDialog(s.index, s.commit);
    ImGui::Separator();
    // One item for the ID the right click was on; off the base ID (and from the keyboard) the stash's
    // commit, and the base's after it.
    idCopyMenuItems({{s.commit.hex(), IdSlot{}}, {s.base.hex(), baseSlot, "base"}});
}

void StashesPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Stashes, open)) {
        ImGui::End();
        return;
    }
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    const auto status = m_session.status();
    // Pop takes the selected stash, else the newest.
    const Selection& sel = m_session.selection();
    int popIndex = 0;
    core::Oid popCommit = m_snapshot->stashes.empty() ? core::Oid() : m_snapshot->stashes.front().commit;
    if (sel.kind == SelKind::Stash)
    {
        // The selected stash may be gone: -1 disables Pop, so it never takes another stash.
        popIndex = -1;
        for (const auto& s : m_snapshot->stashes)
            if (s.commit == sel.id)
            {
                popIndex = s.index;
                popCommit = s.commit;
            }
    }
    const bool hasStashes = !m_snapshot->stashes.empty();
    ImGui::BeginDisabled(!free || !status || status->empty());
    if (button(ICON_MS_ARROW_CIRCLE_DOWN, "Push##stash_push"))
        m_session.showStashDialog();
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Stash the changes in the working tree...");
    sameLineIfFits(buttonWidth(ICON_MS_ARROW_CIRCLE_UP, "Pop"));
    ImGui::BeginDisabled(!free || !hasStashes || popIndex < 0);
    if (button(ICON_MS_ARROW_CIRCLE_UP, "Pop##stash_pop"))
        actions.stashApply(popIndex, popCommit, true, false);
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Apply stash@{%d} and drop it", popIndex);
    sameLineIfFits(buttonWidth(ICON_MS_DELETE_SWEEP, "Clear all..."));
    ImGui::BeginDisabled(!free || m_snapshot->stashes.empty());
    if (button(ICON_MS_DELETE_SWEEP, "Clear all...##clear_stashes"))
        m_session.showClearStashesDialog();
    ImGui::EndDisabled();
    // Only the list scrolls: the controls above stay put.
    beginList();
    m_baseSlots.resize(m_snapshot->stashes.size());
    size_t row = 0;
    for (const auto& s : m_snapshot->stashes) {
        IdSlot& baseSlot = m_baseSlots[row++];
        ImGui::PushID(("stash_" + std::to_string(s.index)).c_str());
        // The message's first line, cut to leave the base and date after it (the ID after ### is unchanged);
        // in a panel too narrow for both the message keeps a minimum and the trailing text is clipped.
        const std::string prefix = "stash@{" + std::to_string(s.index) + "} ";
        const std::string trailing = s.base.shortHex(kShortIdLength) + "  " + core::formatTime(s.time);
        // The hover buttons do what the menu's Apply and Pop do; their strip is left free while the row is hovered.
        const RowAction acts[] = {
            {ICON_MS_UNARCHIVE, "act_apply", "Apply", free},
            {ICON_MS_ARROW_CIRCLE_UP, "act_pop", "Pop", free},
        };
        const float room = std::max(ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(prefix.c_str()).x
                - ImGui::CalcTextSize(trailing.c_str()).x - ImGui::GetStyle().ItemSpacing.x - rowActionsReserve(acts),
            ImGui::GetFontSize() * 8);
        const std::string label = prefix + fitText(std::string(firstLine(s.message)), room);
        const bool selected = m_session.selection().kind == SelKind::Stash && m_session.selection().id == s.commit;
        // SelectOnNav: the nav cursor (arrows) and the selection are one thing; the cursor reaching a row selects it.
        ImGui::SetNextItemAllowOverlap();
        if (selectableText(label, "row", selected, ImGuiSelectableFlags_SelectOnNav | ImGuiSelectableFlags_AllowOverlap))
            m_session.select(Selection{SelKind::Stash, s.commit, s.index});
        const ImGuiLastItemData rowItem = ImGui::GetCurrentContext()->LastItemData;
        if (tooltipAllowed() && itemHoveredForTooltip())
            idTooltip(s.commit.hex(), cachedTooltipText(ImGui::GetItemID(), m_snapshot->generation, [&] {
                return "base " + m_session.shortId(s.base) + "\n" + core::formatTime(s.time)
                    + (s.hasIndexChanges ? "\nhas index changes" : "") + (s.hasUntracked ? "\nhas untracked files" : "");
            }));
        // The menu belongs to the row (the last item before it must be the Selectable).
        if (beginContextMenu("##stash_menu")) {
            stashMenuItems(m_session, s, baseSlot);
            ImGui::EndPopup();
        }
        ImGui::SameLine();
        baseSlot = rowIdText(s.base.hex());
        ImGui::SameLine(0, 0);
        ImGui::TextDisabled("  %s", core::formatTime(s.time).c_str());
        // The buttons come last, so that the base ID and the date (drawn after the row) do not end up over them:
        // the row is the last item again for rowActions.
        ImGui::GetCurrentContext()->LastItemData = rowItem;
        const int action = rowActions(acts, selected);
        if (action == 0)
            actions.stashApply(s.index, s.commit, false, false);
        else if (action == 1)
            actions.stashApply(s.index, s.commit, true, false);
        ImGui::PopID();
    }
    if (m_snapshot->stashes.empty())
        ImGui::TextDisabled("No stashes");
    endList();
    // F2 renames the selected stash.
    if (free && popIndex >= 0 && sel.kind == SelKind::Stash && ImGui::Shortcut(ImGuiKey_F2, ImGuiInputFlags_RouteFocused))
        m_session.showRenameStashDialog(popIndex);
    ImGui::End();
}

// ---- Reflog -------------------------------------------------------------------------------------

// The watcher ignores logs/. A reflog-only write (reset --hard HEAD) moves no ref, so the panel looks at the file.
std::pair<std::uintmax_t, std::filesystem::file_time_type> ReflogPanel::logStamp() const
{
    namespace fs = std::filesystem;
    std::pair<std::uintmax_t, fs::file_time_type> stamp{};
    if (!m_snapshot)
        return stamp;
    const fs::path file = m_ref == "HEAD" ? m_snapshot->gitDir / "logs" / "HEAD" : m_snapshot->commonDir / "logs" / m_ref;
    std::error_code ec;
    stamp.first = fs::file_size(file, ec);
    if (ec)
        return {};
    stamp.second = fs::last_write_time(file, ec);
    return stamp;
}

void ReflogPanel::onSnapshot(const core::SnapshotPtr& snapshot, bool refsChanged)
{
    m_snapshot = snapshot;
    const bool shown = ImGui::GetFrameCount() - m_lastDrawFrame <= 1;
    // shortcut: the stamp is read only when a snapshot comes, so a pure reflog write with no watcher
    // event (update-ref of a ref to its own value) shows on the next snapshot; poll it if users miss it.
    if (refsChanged || (shown && logStamp() != m_logStamp))
        invalidate();
    // The chosen ref is gone: go back to HEAD. The stash ref stays while a stash exists.
    const bool gone = m_ref == "refs/stash" ? m_snapshot->stashes.empty()
        : m_ref.starts_with("refs/heads/") && !m_snapshot->findBranch(m_ref.substr(11));
    if (gone) {
        m_ref = "HEAD";
        m_reflog.reset();
        invalidate();
    }
}

void ReflogPanel::reload()
{
    m_dirty = false;
    m_logStamp = logStamp();
    m_request = m_session.engine().reflog(m_ref);
    m_requested = true;
}

void ReflogPanel::choose(const std::string& ref)
{
    m_ref = ref;
    m_reflog.reset();
    reload();
}

void ReflogPanel::onReflog(const core::ReflogEvent& event)
{
    if (event.request != m_request)
        return;
    m_reflog = event.reflog;
}

void ReflogPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Reflog, open)) {
        ImGui::End();
        return;
    }
    // A panel that was hidden shows no old list while the new one loads.
    const int frame = ImGui::GetFrameCount();
    const bool wasHidden = frame - m_lastDrawFrame > 1;
    m_lastDrawFrame = frame;
    if (wasHidden && logStamp() != m_logStamp)
        m_dirty = true;
    if (m_dirty) {
        if (wasHidden)
            m_reflog.reset();
        reload();
    }
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12);
    if (ImGui::BeginCombo("##reflog_ref", m_ref.c_str())) {
        std::vector<std::string> refs{"HEAD"};
        for (const auto& b : m_snapshot->branches)
            refs.push_back("refs/heads/" + b.name);
        if (!m_snapshot->stashes.empty())
            refs.push_back("refs/stash");
        for (const auto& r : refs)
            if (selectableText(r, "ref_" + rowId(r), r == m_ref))
                choose(r);
        ImGui::EndCombo();
    }
    sameLineIfFits(ImGui::GetFontSize() * 6);
    ImGui::SetNextItemWidth(-FLT_MIN);
    ImGui::InputTextWithHint("##reflog_filter", ICON_MS_SEARCH " Filter", &m_filter.text);
    if (itemHoveredForTooltip())
        tooltip("Comma separates terms. All terms must match. A leading - excludes a term. Use \\ before , or - to match it as text.");
    acceptCommitDrop(m_filter.text);
    const FilterExpr& filter = m_filter.expr();
    if (m_reflog) {
        flattenNextTable(); // the entries are part of the panel's nav layer: the arrows walk them
        if (ImGui::BeginTable("##reflog_table", 3,
                ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Resizable)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Commits");
            ImGui::TableSetupColumn("Message", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Date");
            ImGui::TableHeadersRow();
            if (!m_rowsValid || m_rowsReflog != m_reflog || m_rowsFilter != m_filter.text) {
                m_rows.clear();
                for (size_t i = 0; i < m_reflog->entries.size(); ++i) {
                    const auto& e = m_reflog->entries[i];
                    Row row{i, e.newId.hex(), e.oldId.hex(), e.newId.shortHex(kShortIdLength),
                        e.oldId.isNull() ? std::string(kShortIdLength, '0') : e.oldId.shortHex(kShortIdLength)};
                    if (filter.matches({e.message, row.newHex, row.oldHex}))
                        m_rows.push_back(std::move(row));
                }
                m_rowsReflog = m_reflog;
                m_rowsFilter = m_filter.text;
                m_rowsValid = true;
            }
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(m_rows.size()));
            while (clipper.Step()) {
            for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
                const Row& row = m_rows[static_cast<size_t>(n)];
                const size_t i = row.index;
                const auto& e = m_reflog->entries[i];
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushID(("r" + std::to_string(i)).c_str());
                const std::string& oldText = row.oldShort;
                const std::string arrow = " " ICON_MS_ARROW_RIGHT_ALT " ";
                const std::string label = oldText + arrow + row.newShort + "###reflog_" + std::to_string(i);
                const size_t newAt = oldText.size() + arrow.size();
                // Where the two IDs are drawn (the selectable's text starts at the cursor), for the menu's copy item.
                const float oldLeft = ImGui::GetCursorScreenPos().x;
                const float newLeft = oldLeft + ImGui::CalcTextSize(label.c_str(), label.c_str() + newAt).x;
                const IdSlot oldSlot = idSlotAt(oldLeft, oldText, kIdPrefixLength);
                const IdSlot newSlot = idSlotAt(newLeft, row.newShort, kIdPrefixLength);
                selectableDimRanges(label.c_str(),
                    {{kIdPrefixLength, kShortIdLength}, {newAt + kIdPrefixLength, newAt + kShortIdLength}}, false,
                    ImGuiSelectableFlags_SpanAllColumns);
                if (beginContextMenu("##reflog_menu")) {
                    // One item for the ID the right click was on. Off the IDs (and from the keyboard) the new ID's,
                    // and the old ID's after it so that it stays reachable.
                    idCopyMenuItems({{row.newHex, newSlot}, {row.oldHex, oldSlot, "old", !e.oldId.isNull()}});
                    if (menuItem(ICON_MS_MY_LOCATION, "Reveal new commit"))
                        m_session.revealCommit(e.newId);
                    if (menuItem(ICON_MS_MY_LOCATION, "Reveal old commit", nullptr, false, !e.oldId.isNull()))
                        m_session.revealCommit(e.oldId);
                    ImGui::Separator();
                    const bool free = m_session.actions().busy().empty();
                    if (menuItem(ICON_MS_ADD, "Create branch from new...", nullptr, false, free))
                        m_session.showCreateBranchDialog(row.newHex);
                    if (menuItem(ICON_MS_ADD, "Create branch from old...", nullptr, false, free && !e.oldId.isNull()))
                        m_session.showCreateBranchDialog(row.oldHex);
                    ImGui::EndPopup();
                }
                ImGui::TableSetColumnIndex(1);
                textElided(e.message);
                ImGui::TableSetColumnIndex(2);
                ImGui::TextUnformatted(core::formatTime(e.time).c_str());
                ImGui::PopID();
            }
            }
            ImGui::EndTable();
        }
    }
    ImGui::End();
}

// ---- Operations ---------------------------------------------------------------------------------

namespace {

// A ref as the tooltip names it: a keep ref is "detached <short ID>", the others by their full name.
std::string refChangeName(const std::string& ref)
{
    if (!gg::keep::isKeepRef(ref))
        return ref;
    return "detached " + ref.substr(std::string(gg::keep::kPrefix).size()).substr(0, 10);
}

} // namespace

void OperationsPanel::draw(bool* open)
{
    if (!ImGui::Begin(panel::Operations, open)) {
        ImGui::End();
        return;
    }
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    ImGui::BeginDisabled(!free);
    if (button(ICON_MS_UNDO, "Undo###ops_undo"))
        actions.undo(false);
    sameLineIfFits(buttonWidth(ICON_MS_REDO, "Redo"));
    if (button(ICON_MS_REDO, "Redo###ops_redo"))
        actions.undo(true);
    ImGui::EndDisabled();
    const auto& ops = m_session.operations();
    flattenNextTable(); // the rows are part of the panel's nav layer: the arrows walk them
    if (ImGui::BeginTable("##ops_table", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Time");
        ImGui::TableSetupColumn("Source");
        ImGui::TableSetupColumn("Operation", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        ImGuiListClipper clipper; // newest first; no filter, so the row index maps to the list directly
        clipper.Begin(static_cast<int>(ops.size()));
        while (clipper.Step()) {
        for (int n = clipper.DisplayStart; n < clipper.DisplayEnd; ++n) {
            const auto& op = ops[ops.size() - 1 - static_cast<size_t>(n)];
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::PushID(("op_" + op.id).c_str());
            const std::string time = core::formatTime(op.time / 1000, true);
            selectable((time + "###row").c_str(), false, ImGuiSelectableFlags_SpanAllColumns);
            if (itemHoveredForTooltip() && !op.refs.empty() && beginTooltip()) {
                // A running operation records its refs as it goes (merged per ref: the new value changes): the revision
                // follows them. The text is the lines joined with '\n', drawn one tooltipText per line as before.
                ImGuiID revision = ImHashData(&op.ended, sizeof op.ended, static_cast<ImGuiID>(op.refs.size()));
                for (const auto& r : op.refs)
                    revision = ImHashStr(r.newValue.c_str(), r.newValue.size(), revision);
                const std::string* const lines = &cachedTooltipText(ImGui::GetItemID(), revision, [&] {
                    std::string text;
                    for (const auto& r : op.refs)
                        text += (text.empty() ? "" : "\n") + refChangeName(r.ref) + ": " + r.oldValue.substr(0, 10)
                            + " " ICON_MS_ARROW_RIGHT_ALT " " + r.newValue.substr(0, 10);
                    return text;
                });
                for (size_t from = 0; from <= lines->size();) {
                    const size_t eol = std::min(lines->find('\n', from), lines->size());
                    tooltipText(std::string_view(*lines).substr(from, eol - from));
                    from = eol + 1;
                }
                ImGui::EndTooltip();
            }
            if (beginContextMenu("##op_menu")) {
                if (menuItem(ICON_MS_RESTORE, "Restore (undo this operation)", nullptr, false, free && op.restorable() && !op.keepOnly()))
                    actions.confirmRestore(op.id);
                if (menuItem(ICON_MS_CONTENT_COPY, "Copy operation ID"))
                    ImGui::SetClipboardText(op.id.c_str());
                ImGui::EndPopup();
            }
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(op.src == "git" ? "git" : op.src.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::Text("%s%s", op.label.c_str(), op.ok ? "" : " (failed)");
            ImGui::PopID();
        }
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

} // namespace ggui
