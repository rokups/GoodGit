// History panel (product spec §4.2): commit graph with lanes, badges, virtual Working tree and
// Index rows, scope, search, reveal, "Show more" and merge collapsing.
#pragma once

#include "panels/CommitMenu.hpp"
#include "shell/Session.hpp"
#include "util/Ui.hpp"

#include <core/Engine.hpp>

#include <imgui.h>
#include <imgui_internal.h>

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ggui {

// One History pill: a branch with its remotes of the same short name ("main@origin@upstream"), or one other ref.
struct RefPill {
    core::RefBadge target;               // the ref that clicks, menus, drags and drops use
    std::string shortName;               // the shown name: the branch's short name, or the ref's name
    std::vector<core::RefBadge> remotes; // the "@remote" parts, snapshot order
    bool hasLocal = false;
};
std::vector<RefPill> refPills(const std::vector<core::RefBadge>& refs,
    const std::function<bool(const core::RefBadge&)>& shown, const core::Snapshot& snap);

class HistoryPanel {
public:
    static constexpr int kPageSize = 2000;
    static constexpr int kMaxRevealExpands = 32; // stops a reveal that expands without end

    explicit HistoryPanel(Session& session);

    void onSnapshot(const core::SnapshotPtr& snapshot, bool refsChanged);
    // Hides the branches in `now` that `before` lacks, where a category or group of hidden branches holds them or
    // the "hide new branches" setting says so, and the tags in `now` that `before` lacks when the "hide new tags"
    // setting says so. The checked-out branch stays shown. Returns whether it hid any.
    bool hideNewRefs(const core::Snapshot& before, const core::Snapshot& now);
    void onStatus(const core::StatusPtr& status);
    void onHistory(core::HistoryEvent& event);
    void onReveal(const core::RevealEvent& event);
    void onSearch(const core::SearchEvent& event);
    void onTaskFinished(const core::TaskFinishedEvent& event);
    void onConflicts(const core::ConflictsEvent& event);
    // Reloads when the remote tag names change which commits are published.
    void onRemoteTags();
    void draw(bool* open);

    void reload();
    void reveal(const core::Oid& id);
    void showMore();

    // Scope (side panels): visibility of refs by full name.
    // The checked-out branch always counts as visible. The stored hidden set does not change for it.
    // The stored setting only. Toggles use it, so a click can unhide the checked-out branch.
    bool refStoredVisible(const std::string& fullName) const { return !m_hidden.count(fullName); }
    bool refVisible(const std::string& fullName) const
    {
        // No string is built here: the side panels call this for each ref in each frame.
        constexpr std::string_view heads = "refs/heads/";
        if (m_snapshot && !m_snapshot->headDetached && fullName.size() == heads.size() + m_snapshot->headBranch.size()
            && fullName.compare(0, heads.size(), heads) == 0 && fullName.compare(heads.size(), std::string::npos, m_snapshot->headBranch) == 0)
            return true;
        return !m_hidden.count(fullName);
    }
    void toggleRef(const std::string& fullName, bool only);
    // Hides every branch, remote-tracking branch and tag except `fullNames` (toggleRef's Ctrl-click).
    void showOnlyRefs(const std::vector<std::string>& fullNames);
    void showAllRefs();
    // Shows or hides every ref in `fullNames` at once (Branches: Show all / Hide all).
    void setRefsVisible(const std::vector<std::string>& fullNames, bool visible);

    // Reads m_hidden from the settings for the first snapshot; names of refs that no longer exist are dropped.
    void loadHidden();
    // Drops names of refs that no longer exist from m_hidden. Returns true if it dropped any.
    bool pruneHidden();
    // Writes m_hidden to the settings (after each change).
    void storeHidden();

    void toggleMerge(const core::Oid& id);
    void drawMergeIcon(const core::HistoryRow& row);
    // A merge row offers Collapse/Expand only when collapsing hides commits.
    bool mergeToggle(const core::HistoryRow& row) const
    {
        return row.parents.size() > 1 && row.collapsible && !(row.collapsed && m_complete && row.collapsedCount == 0);
    }
    const core::HistoryRow* row(const core::Oid& id) const;
    // Whether `id` has `ancestor` among its ancestors in the loaded history (UI thread).
    bool descendsFrom(const core::Oid& id, const core::Oid& ancestor) const;
    bool onOneLine(const core::Oid& a, const core::Oid& b) const;
    bool lineToTip(const core::Oid& commit, const core::Oid& through) const;
    bool walkLineToTip(const core::Oid& commit, const core::Oid& through) const;
    // Commits Ctrl-clicked in addition to the selection (New with several parents = merge).
    const std::vector<core::Oid>& extraSelection() const { return m_extra; }
    // The last selectionShape() result with the inputs it came from (a menu asks it in each frame).
    struct ShapeMemo {
        bool valid = false;
        SelKind kind = SelKind::None;
        core::Oid id;
        std::vector<core::Oid> extra;
        size_t gen = 0, rows = 0;
        SelectionShape shape;
    };
    mutable ShapeMemo shapeMemo;
    size_t rowsGen() const { return m_rowsGen; }
    // The stage target of the last reload (a test reads it; the batch size changes the swap size).
    size_t lastStageTarget() const { return m_stageTarget; }
    // The two selected commits (the primary one and one extra) as the lower row (older in list order) and
    // the upper row, in the order of all loaded rows. Empty with any other selection or a commit that is not loaded.
    struct CommitPair {
        core::Oid older, newer;
        bool operator==(const CommitPair&) const = default;
    };
    std::optional<CommitPair> selectedPair() const;
    const std::vector<core::HistoryRow>& rows() const { return m_rows; }
    // The loaded commits whose parent is `id`. Scans the rows once for each commit and row set.
    const std::vector<core::Oid>& childrenOf(const core::Oid& id);
    // The action line of the drag tooltip (empty with no drag or no action).
    const std::string& dropHint() const { return m_dropHint; }
    // Ids of the rows currently shown (after the filter), in order.
    std::vector<core::Oid> visibleIds() const;
    bool searchActive() const { return !m_appliedFilter.empty(); }
    const std::string& filterText() const { return m_filter; }
    bool conflictedOnly() const; // the "Conflicted only" filter (a view setting, kept in imgui.ini); false while gg.firstClassConflicts is off
    // Selects the next (+1) / previous (-1) conflicted commit (F7 / Shift+F7).
    void selectConflicted(int direction);
    // Up / Down: one step along the first-parent path, or (rowOrder) to the next row in list order.
    void selectStep(int direction, bool rowOrder);
    // The visible index of the step target (-1: none); pos is the visible index of the selected commit.
    int stepTarget(int direction, bool rowOrder, int& pos) const;
    // Test hooks: the stepTarget calls, and the calls that scanned the rows (the rest came from the cache).
    int stepCalls() const { return m_stepCalls; }
    int stepScans() const { return m_stepScans; }
    int revealCalls() const { return m_revealCalls; } // test hook: the reveal() calls (the HEAD button)
    bool loading() const { return m_loading; }
    size_t toggledMergeCount() const { return m_toggledMerges.size(); } // test hook
    bool truncated() const { return m_truncated; }
    // Indexes into rows() of the rows currently shown, in order.
    std::vector<int> visibleIndexes() const;
    // Last frame: every drawn row started exactly one row height below the previous one.
    bool rowPitchConsistent() const { return m_rowPitchOk; }
    bool graphShown() const { return m_graphShown; }
    bool graphColumnShown() const { return m_graphColumn; }
    // Whether the list scrolled within the last moment (tooltips are held back meanwhile).
    bool scrolling() const { return m_scrolling; }
    // The X range of the highlighted prefix of the ID column, from the last drawn row.
    ImVec2 idPrefixRange() const { return m_idSlot.prefix; }

private:
    bool firstClassOn() const; // gg.firstClassConflicts, false until the config is read
    core::HistoryScope buildScope() const;
    void drawRow(const core::HistoryRow& row, int index, float laneWidth);
    // Whether a row draws the badge of `ref` (stashes shown, ref not hidden).
    bool refShown(const core::RefBadge& ref) const;
    // The pill's label: icon, name (elided to the settings' prefix and suffix unless `full`), the "@remote" parts
    // and the ID "###badge_<target name>".
    std::string badgeLabel(const RefPill& pill, bool full) const;
    // Draws the badge of `ref` in the color of its kind (the row and its tooltip both use it).
    // `dimFrom`: the byte of `label` where the dimmed "@remote" parts start (npos: none).
    void drawRefBadge(const core::RefBadge& ref, const std::string& label, size_t dimFrom = std::string::npos) const;
    // The tip that an Alt drop of the commit `id` rebases (the commit menu's rule); `why` is set when it has none.
    RebaseSource sourceRebase(const core::Oid& id) const;
    // Draws the pill of the local branch `name`, as its badge in the graph (the drag tooltip uses it).
    void drawBranchPill(const std::string& name) const;
    bool selectRange(const core::Oid& id);
    void drawVirtualRow(const char* id, const char* label, SelKind kind, float laneWidth);
    void drawRowMenu(const core::HistoryRow& row);
    // Reveals a parent; a collapsed merge that hides it is expanded (onReveal).
    void goToParent(core::Oid id);
    // A reveal that a collapsed merge hid: expands the merge and reveals again. False when the notice shows.
    bool revealExpand(const core::RevealEvent& event);
    void drawGoToItems(const core::HistoryRow& from, bool single);
    // Runs the search for m_filter (typed, dropped or set by a menu item).
    void applyFilter();
    void selectForMenu(const core::HistoryRow& row);
    void drawBadgeMenu();

    Session& m_session;
    core::SnapshotPtr m_snapshot;
    std::vector<std::string> m_loadedRemoteTags; // remoteTags of the last history query
    std::vector<core::HistoryRow> m_rows;
    std::unordered_map<core::Oid, int, core::OidHash> m_index;
    // childrenOf cache; the key is the commit, the row count (appends) and m_rowsGen (resets and swaps).
    core::Oid m_childrenOf;
    size_t m_childrenRows = 0;
    mutable std::unordered_map<std::string, bool> m_descends; // descendsFrom answers; see m_descendsGen
    mutable size_t m_descendsGen = 0, m_descendsRows = 0;
    // For descendsFrom, reset like m_descends: the children of each loaded commit, and all descendants of one commit.
    mutable std::unordered_map<core::Oid, std::vector<core::Oid>, core::OidHash> m_childMap;
    mutable core::Oid m_descendantsOf;
    mutable std::unordered_set<core::Oid, core::OidHash> m_descendants;
    mutable std::unordered_map<std::string, bool> m_lines; // lineToTip answers, reset like m_descends
    mutable size_t m_lineGen = 0, m_lineRows = 0;
    mutable const void* m_lineSnap = nullptr; // the tip depends on the snapshot
    size_t m_rowsGen = 1; // bumped when m_rows is cleared or replaced: a freed buffer address can come back
    size_t m_childrenGen = 0;
    std::vector<core::Oid> m_children;
    // A reload's rows gather here while the previous rows stay on screen, until there are as
    // many or the walk ends (no short list and scrollbar jump in between).
    bool m_staging = false;
    size_t m_stageTarget = 0;
    size_t m_lastShownRow = 0; // the last row the clipper drew; sizes the stage target
    std::vector<core::HistoryRow> m_stagedRows;
    std::unordered_map<core::Oid, int, core::OidHash> m_stagedIndex;
    core::RequestId m_query = 0;
    core::RequestId m_revealRequest = 0;
    int m_revealExpands = 0; // merges that the current reveal expanded
    bool m_loading = false;
    bool m_complete = false;
    bool m_truncated = false;
    int m_maxLanes = 1;
    int m_limit = kPageSize;
    bool m_hasStaged = false;
    bool m_hasWorktreeChanges = false;
    bool m_nativeConflicts = false;

    // Full names of the hidden refs. Each worktree has its own list (settings.json, Settings::hiddenRefs).
    std::set<std::string> m_hidden;
    std::vector<core::Oid> m_toggledMerges; // differ from the default (collapsed)

    std::string m_filter;
    std::string m_appliedFilter;
    core::RequestId m_searchRequest = 0;
    std::unordered_set<core::Oid, core::OidHash> m_matches;

    std::vector<core::Oid> m_extra;
    std::optional<core::Oid> m_rangeAnchor; // the row Shift-click and Shift+arrow extend from
    std::optional<core::Oid> m_pendingReveal;
    bool m_scrollToSelection = false;
    std::vector<int> m_visible; // indexes into m_rows (filtered)
    bool m_visibleDirty = true;
    size_t m_visibleGen = 1; // bumped when m_visible is rebuilt
    // stepTarget answers, one for each (direction, rowOrder); valid while the key below is unchanged.
    struct StepCache {
        bool valid = false;
        SelKind kind = SelKind::None;
        core::Oid id;
        size_t rowsGen = 0, rows = 0, visibleGen = 0;
        int pos = -1, target = -1;
    };
    mutable StepCache m_stepCache[4];
    mutable int m_stepCalls = 0;
    mutable int m_stepScans = 0;
    int m_revealCalls = 0;
    int stepTargetScan(int direction, bool rowOrder, int& pos) const;
    bool m_lastConflictedOnly = false; // conflictedOnly() when m_visible was last built
    // What a drop does now, for the drag tooltip: the target sets Next in a frame, the tooltip shows the value of the frame before.
    std::string m_dropHint, m_dropHintNext;
    std::vector<std::pair<int, float>> m_rowTops; // (display index, top y) drawn this frame
    // Where the badges of a row were (last frame): a drag of a branch badge and a right click on a badge find
    // theirs here.
    struct BadgeRect {
        ImRect rect;
        core::RefKind kind;
        std::string name;
    };
    std::unordered_map<core::Oid, std::vector<BadgeRect>, core::OidHash> m_badgeRects;
    // A commit dropped without a modifier waits for the chooser (source, target).
    std::optional<std::pair<core::Oid, core::Oid>> m_pendingDrop;
    bool m_openChooser = false; // the drop just happened: open the chooser (once; closing it cancels)
    std::vector<BadgeRect> m_rowBadges; // the badges of the row being drawn
    // The menu of the badge that was right-clicked: its ref, and the popup opens once after the table.
    core::RefKind m_badgeMenuKind = core::RefKind::LocalBranch;
    std::string m_badgeMenuName;
    core::Oid m_badgeMenuRow; // the commit of the row the badge is on
    bool m_openBadgeMenu = false;
    // A double click on the row, or on one of its badges (`badge`; null outside them): a check out, by the same
    // rules for both (see the body). Several branches on the row open the chooser after the table.
    void checkoutOnDoubleClick(const core::HistoryRow& row, const BadgeRect* badge);
    void drawCheckoutChooser();
    std::vector<std::string> m_chooserBranches; // the local branches the chooser offers
    core::Oid m_chooserRow;                      // the commit of the double-clicked row
    bool m_openCheckoutChooser = false;
    std::optional<core::Oid> m_firstClickRow; // the row that got the last first click (a double click needs it)
    void dragAndDrop(const core::HistoryRow& row, int index);
public: // test hook: the drop decision
    // What a drop of the commit `source` on the zone of `row` does. The line, the tooltip hint and the drop use it.
    enum class DropZone { Top, Middle, Bottom };
    enum class DropAct { None, Busy, ReorderAbove, ReorderBelow, MoveBefore, MoveAfter, Squash, Rebase, Chooser };
    struct DropPlan {
        DropAct act = DropAct::None;
        RebaseSource rebase; // the tip to rebase (act Rebase)
        std::string hint;    // the line of the drag tooltip
    };
    DropPlan planDrop(bool free, const core::Oid& source, const core::HistoryRow& row, int index, DropZone zone) const;
private:
    void drawDropChooser();
    // A branch dropped on a row (without Shift) waits for the menu: the branch, the row, and the local branch
    // the drop was on ("" = the target is the commit).
    struct BranchDrop {
        std::string branch;
        core::Oid row;
        std::string targetBranch;
    };
    std::optional<BranchDrop> m_branchDrop;
    bool m_openBranchDrop = false; // the drop just happened: open the menu (once; closing it cancels)
    void drawBranchDropChooser();
    void moveBranchHere(const core::BranchInfo& branch, const std::string& commit);
    bool m_rowPitchOk = true;
    // The graph column is hidden while a filter is active (the graph of filtered rows is broken).
    bool m_graphShown = true;
    IdSlot m_idSlot{}; // the ID column of the last drawn row (the row's menu is drawn before the ID, so it uses the previous one)
    ImVec2 m_menuItemSpacing{}; // the style's ItemSpacing, before the table zeroes it (for the row context menu)
    // With the graph in the Description column (setting historyGraphInDescription) there is no graph column.
    bool m_graphColumn = true;
    int column(int c) const { return m_graphColumn ? c : c - 1; }

    // Scroll anchoring: the rows in view (top first) and their slots (Working tree / Index rows
    // count), captured each frame; when the rows change the scroll moves so the first of them
    // still in the list stays where it was.
    struct ScrollAnchor {
        std::vector<core::Oid> ids;
        std::vector<int> slots;
        float scrollY = 0.0f;
    };
    void restoreScrollAnchor(int virtualRows, float pitch);
    void captureScrollAnchor(int virtualRows);
    std::optional<ScrollAnchor> m_anchor;
    bool m_restoreAnchor = false;
    std::optional<float> m_wantScroll; // re-applied until the table reaches it (content may lag)
    int m_wantScrollFrames = 0;
    int m_virtualRows = 0;
    // Tooltips wait until the list stops scrolling.
    float m_lastScrollY = 0.0f;
    double m_scrolledAt = -1.0;
    bool m_scrolling = false;
};

} // namespace ggui
