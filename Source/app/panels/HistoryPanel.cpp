#include "panels/HistoryPanel.hpp"
#include "panels/CommitMenu.hpp"
#include "panels/Graph.hpp"
#include "panels/SidePanels.hpp"

#include "shell/App.hpp"
#include "shell/Theme.hpp"
#include "shell/Widgets.hpp"
#include "util/Frames.hpp"
#include "util/Ui.hpp"

#include <libgg/FilterExpr.hpp>
#include <libgg/Keep.hpp>

#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <ctime>

namespace ggui {

using graph::inset;
using graph::laneX;

HistoryPanel::HistoryPanel(Session& session) : m_session(session) { }

bool HistoryPanel::conflictedOnly() const
{
    // Off, the filter has no effect and no control; the stored setting stays.
    return firstClassOn() && m_session.app().settings().data().historyConflictedOnly;
}

// Never runs git (the session returns the last known value on the UI thread).
bool HistoryPanel::firstClassOn() const { return m_session.firstClassConflicts(); }

core::HistoryScope HistoryPanel::buildScope() const
{
    core::HistoryScope scope;
    scope.toggledMerges = m_toggledMerges;
    for (const auto& t : m_snapshot->tags)
        for (const auto& [remote, r] : m_session.remoteTags())
            if (r.ok && r.tags.count(t.name)) {
                scope.remoteTags.push_back(t.name);
                break;
            }
    std::sort(scope.remoteTags.begin(), scope.remoteTags.end());
    if (m_hidden.empty())
        return scope;
    scope.allRefs = false;
    const auto& s = *m_snapshot;
    for (const auto& b : s.branches)
        if (refVisible("refs/heads/" + b.name))
            scope.refs.push_back("refs/heads/" + b.name);
    for (const auto& r : s.remoteBranches)
        if (refVisible("refs/remotes/" + r.name))
            scope.refs.push_back("refs/remotes/" + r.name);
    for (const auto& t : s.tags)
        if (refVisible("refs/tags/" + t.name))
            scope.refs.push_back("refs/tags/" + t.name);
    for (const auto& k : s.kept)
        if (refVisible(gg::keep::refName(k.id.hex())))
            scope.refs.push_back(gg::keep::refName(k.id.hex()));
    // HEAD follows its branch; a detached HEAD is always shown.
    if (s.headDetached || refVisible("refs/heads/" + s.headBranch))
        scope.refs.push_back("HEAD");
    return scope;
}

void HistoryPanel::reload()
{
    if (m_query)
        m_session.engine().cancel(m_query);
    m_limit = std::max(m_limit, kPageSize);
    core::HistoryScope scope = buildScope();
    m_loadedRemoteTags = scope.remoteTags;
    m_query = m_session.engine().loadHistory(std::move(scope), m_limit, m_snapshot);
    if (!m_snapshot->tags.empty())
        m_session.requestRemoteTagsIfStale(); // a no-op when fresh
    m_loading = true;
    m_badgeRects.clear(); // rows of an older snapshot never draw again; the shown rows refill it next frame
    // The load cancels a reveal in flight: ask again, behind the load.
    if (m_revealRequest && m_pendingReveal)
        m_revealRequest = m_session.engine().revealCommit(*m_pendingReveal);
}

namespace {

// One branch of a snapshot: its full ref, its category ("heads", "remotes/<remote>", "kept") and its name
// below the category (the part that groups split at '/').
struct BranchRef {
    std::string full;
    std::string category;
    std::string rest;
};

std::vector<BranchRef> branchRefs(const core::Snapshot& s)
{
    std::vector<BranchRef> out;
    for (const auto& b : s.branches)
        out.push_back({"refs/heads/" + b.name, "heads", b.name});
    for (const auto& r : s.remoteBranches)
        out.push_back({"refs/remotes/" + r.name, "remotes/" + r.remote, r.name.substr(std::min(r.name.size(), r.remote.size() + 1))});
    for (const auto& k : s.kept)
        out.push_back({gg::keep::refName(k.id.hex()), "kept", k.id.hex()});
    return out;
}

} // namespace

bool HistoryPanel::hideNewRefs(const core::Snapshot& before, const core::Snapshot& now)
{
    // The scopes holding a branch: its category, then each folder prefix of its name ("a/", "a/b/"). A key is
    // the category, a NUL and the prefix.
    auto scopes = [](const BranchRef& r) {
        std::vector<std::string> keys{r.category + '\0'};
        for (size_t slash = r.rest.find('/'); slash != std::string::npos; slash = r.rest.find('/', slash + 1))
            keys.push_back(r.category + '\0' + r.rest.substr(0, slash + 1));
        return keys;
    };
    // One pass over the existing branches: how many each scope holds, and how many of them are shown.
    struct Tally {
        size_t count = 0, shown = 0;
    };
    std::unordered_map<std::string, Tally> tally;
    std::set<std::string> known;
    for (const auto& r : branchRefs(before)) {
        known.insert(r.full);
        const bool shown = !m_hidden.count(r.full); // the stored setting, not the HEAD rule
        for (const auto& key : scopes(r)) {
            Tally& t = tally[key];
            ++t.count;
            t.shown += shown ? 1 : 0;
        }
    }
    const bool hideByDefault = m_session.app().settings().data().branchesHideNew;
    std::vector<std::string> hide;
    for (const auto& n : branchRefs(now)) {
        if (known.count(n.full) || (!now.headDetached && n.full == "refs/heads/" + now.headBranch))
            continue;
        // A scope whose existing branches are all hidden hides the new one as well. The setting does not
        // apply to kept commits.
        bool hidden = hideByDefault && n.category != "kept";
        for (const auto& key : scopes(n)) {
            const auto it = tally.find(key);
            if (it != tally.end() && it->second.count > 0 && it->second.shown == 0) {
                hidden = true;
                break;
            }
        }
        if (hidden)
            hide.push_back(n.full);
    }
    // Tags have no groups: only the setting applies.
    if (m_session.app().settings().data().tagsHideNew) {
        std::set<std::string> knownTags;
        for (const auto& t : before.tags)
            knownTags.insert(t.name);
        for (const auto& t : now.tags)
            if (!knownTags.count(t.name))
                hide.push_back("refs/tags/" + t.name);
    }
    for (const auto& name : hide)
        m_hidden.insert(name);
    return !hide.empty();
}

void HistoryPanel::onSnapshot(const core::SnapshotPtr& snapshot, bool refsChanged)
{
    const core::SnapshotPtr before = m_snapshot;
    m_snapshot = snapshot;
    if (!before)
        loadHidden();
    if (before && refsChanged) {
        // Prune first: a new ref with the name of a deleted ref must not stay hidden.
        const bool pruned = pruneHidden();
        if (hideNewRefs(*before, *snapshot) || pruned)
            storeHidden();
    }
    // Hidden refs that no longer exist leave the scope (buildScope).
    if (refsChanged)
        reload();
}

void HistoryPanel::loadHidden()
{
    const std::string& key = m_session.repoStateKey();
    if (key.empty() || !m_snapshot)
        return;
    m_hidden = m_session.app().settings().hiddenRefs(key, m_snapshot->worktreeId);
    if (pruneHidden())
        storeHidden();
}

bool HistoryPanel::pruneHidden()
{
    const auto& s = *m_snapshot;
    std::set<std::string> existing;
    for (const auto& b : s.branches)
        existing.insert("refs/heads/" + b.name);
    for (const auto& r : s.remoteBranches)
        existing.insert("refs/remotes/" + r.name);
    for (const auto& t : s.tags)
        existing.insert("refs/tags/" + t.name);
    for (const auto& k : s.kept)
        existing.insert(gg::keep::refName(k.id.hex()));
    return std::erase_if(m_hidden, [&](const std::string& n) { return !existing.count(n); }) > 0;
}

void HistoryPanel::storeHidden()
{
    if (m_snapshot)
        m_session.app().settings().setHiddenRefs(m_session.repoStateKey(), m_snapshot->worktreeId, m_hidden);
}

void HistoryPanel::onStatus(const core::StatusPtr& status)
{
    m_hasStaged = !status->staged.empty();
    m_hasWorktreeChanges = !status->empty();
    m_nativeConflicts = !status->conflicted.empty();
    if (!m_hasStaged && m_session.selection().kind == SelKind::Index)
        m_session.select(Selection{SelKind::WorkingTree, {}, -1});
}

void HistoryPanel::onHistory(core::HistoryEvent& event)
{
    auto& batch = *event.batch;
    // (Batches from reveal/show-more belong to the current query's walk.)
    if (batch.query != m_query && event.request != m_query)
        return;
    if (batch.reset) {
        m_stagedRows.clear();
        m_stagedIndex.clear();
        m_staging = !m_rows.empty();
        // Swap early, but keep the selection and the shown rows in the partial list.
        size_t keep = std::max<size_t>(kPageSize, m_lastShownRow + kPageSize);
        for (size_t i = 0; i < m_rows.size(); ++i) {
            const auto& id = m_rows[i].id;
            if (m_session.selection().id == id || std::find(m_extra.begin(), m_extra.end(), id) != m_extra.end())
                keep = std::max(keep, i + 1);
        }
        m_stageTarget = std::min(m_rows.size(), keep);
        if (!m_staging) {
            m_rows.clear();
            ++m_rowsGen;
            m_index.clear();
            m_visibleDirty = true;
        }
    }
    auto& rows = m_staging ? m_stagedRows : m_rows;
    auto& index = m_staging ? m_stagedIndex : m_index;
    for (auto& row : batch.rows) {
        index[row.id] = static_cast<int>(rows.size());
        rows.push_back(std::move(row));
    }
    batch.rows.clear();
    for (const auto& [merge, count] : batch.collapsedCounts)
        if (auto it = index.find(merge); it != index.end())
            rows[static_cast<size_t>(it->second)].collapsedCount = count;
    if (m_staging) {
        if (m_stagedRows.size() < m_stageTarget && !batch.complete && !batch.truncated)
            return; // the previous rows stay until the new ones fill their place
        m_rows = std::move(m_stagedRows);
        ++m_rowsGen;
        m_index = std::move(m_stagedIndex);
        m_stagedRows.clear();
        m_stagedIndex.clear();
        m_staging = false;
    }
    if (batch.complete) // a partial list can still lack a selected commit
        std::erase_if(m_extra, [&](const core::Oid& id) { return !m_index.count(id); }); // ids gone after a rewrite
    m_complete = batch.complete;
    // shortcut: a toggle for a merge with no row stays while a merge hides commits or a ref is hidden (the
    // merge can be hidden or out of scope, and a toggle is cheap); pruning then needs a git lookup.
    if (batch.complete && m_hidden.empty()
        && std::none_of(m_rows.begin(), m_rows.end(), [](const core::HistoryRow& r) { return r.collapsedCount > 0; }))
        std::erase_if(m_toggledMerges, [&](const core::Oid& id) { return !m_index.count(id); }); // gone after a rewrite
    m_truncated = batch.truncated;
    m_maxLanes = std::max(1, batch.maxLanes);
    m_visibleDirty = true;
    if (batch.complete || batch.truncated)
        m_loading = false;
    if (m_pendingReveal && m_index.count(*m_pendingReveal)) {
        m_session.selectCommit(*m_pendingReveal);
        m_pendingReveal.reset();
        m_scrollToSelection = true;
    }
    if (!m_appliedFilter.empty() && (batch.complete || batch.truncated))
        m_searchRequest = m_session.engine().searchHistory(m_appliedFilter);
}

void HistoryPanel::onTaskFinished(const core::TaskFinishedEvent& event)
{
    if (event.request == m_query)
        m_loading = false;
    if (event.request == m_revealRequest) {
        m_revealRequest = 0;
        if (event.cancelled)
            m_pendingReveal.reset();
    }
}

void HistoryPanel::onRemoteTags()
{
    if (m_snapshot && buildScope().remoteTags != m_loadedRemoteTags)
        reload();
}

void HistoryPanel::onConflicts(const core::ConflictsEvent& event)
{
    for (const auto& id : event.scanned)
        if (auto it = m_index.find(id); it != m_index.end())
            m_rows[static_cast<size_t>(it->second)].conflicted = false;
    for (const auto& c : event.commits)
        if (auto it = m_index.find(c.commit); it != m_index.end())
            m_rows[static_cast<size_t>(it->second)].conflicted = true;
    if (conflictedOnly())
        m_visibleDirty = true;
}

void HistoryPanel::selectConflicted(int direction)
{
    if (m_visibleDirty) {
        m_visible = visibleIndexes();
        ++m_visibleGen;
        m_visibleDirty = false;
    }
    int pos = direction > 0 ? -1 : static_cast<int>(m_visible.size());
    const Selection& sel = m_session.selection();
    if (sel.kind == SelKind::Commit)
        for (size_t i = 0; i < m_visible.size(); ++i)
            if (m_rows[static_cast<size_t>(m_visible[i])].id == sel.id)
                pos = static_cast<int>(i);
    for (int i = pos + direction; i >= 0 && i < static_cast<int>(m_visible.size()); i += direction) {
        const auto& row = m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(i)])];
        if (row.conflicted) {
            m_session.selectCommit(row.id);
            m_scrollToSelection = true;
            return;
        }
    }
}

int HistoryPanel::stepTarget(int direction, bool rowOrder, int& pos) const
{
    ++m_stepCalls;
    // The answer depends on the selection, the rows and the visible list only: keep it for each query.
    StepCache& c = m_stepCache[(direction > 0 ? 1 : 0) + (rowOrder ? 2 : 0)];
    const Selection& selNow = m_session.selection();
    if (c.valid && c.kind == selNow.kind && c.id == selNow.id && c.rowsGen == m_rowsGen && c.rows == m_rows.size()
        && c.visibleGen == m_visibleGen) {
        pos = c.pos;
        return c.target;
    }
    ++m_stepScans;
    const int target = stepTargetScan(direction, rowOrder, pos);
    c = {true, selNow.kind, selNow.id, m_rowsGen, m_rows.size(), m_visibleGen, pos, target};
    return target;
}

int HistoryPanel::stepTargetScan(int direction, bool rowOrder, int& pos) const
{
    const Selection& sel = m_session.selection();
    pos = -1;
    if (sel.kind != SelKind::Commit)
        return -1;
    const auto at = [&](int i) -> const core::HistoryRow& { return m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(i)])]; };
    for (size_t i = 0; i < m_visible.size(); ++i)
        if (at(static_cast<int>(i)).id == sel.id)
            pos = static_cast<int>(i);
    if (pos < 0)
        return -1;
    int target = -1;
    const core::HistoryRow& cur = at(pos);
    if (rowOrder) {
        target = pos + direction;
    } else if (direction > 0) {
        // Down: the first parent continues the path of the commit.
        if (!cur.parents.empty())
            for (int i = pos + 1; i < static_cast<int>(m_visible.size()); ++i)
                if (at(i).id == cur.parents[0]) {
                    target = i;
                    break;
                }
    } else {
        // Up: a child that has this commit as its first parent; the child on the same lane first, else the nearest.
        for (int i = pos - 1; i >= 0; --i) {
            const auto& r = at(i);
            if (r.parents.empty() || r.parents[0] != cur.id)
                continue;
            if (target < 0 || (r.lane == cur.lane && at(target).lane != cur.lane))
                target = i;
        }
    }
    return target >= 0 && target < static_cast<int>(m_visible.size()) ? target : -1;
}

void HistoryPanel::selectStep(int direction, bool rowOrder)
{
    int pos = -1;
    const int target = stepTarget(direction, rowOrder, pos);
    if (target < 0)
        return; // the end of the path: the selection stays
    const core::Oid id = m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(target)])].id;
    m_extra.clear();
    m_session.selectCommit(id);
    m_rangeAnchor = id;
    m_scrollToSelection = true;
}

void HistoryPanel::onReveal(const core::RevealEvent& event)
{
    if (event.request != m_revealRequest)
        return;
    m_revealRequest = 0;
    if (event.found) {
        m_session.selectCommit(event.id);
        m_scrollToSelection = true;
    } else if (revealExpand(event)) {
        return; // the new request answers
    } else {
        m_session.app().notify(App::Notice::Warning, "Reveal", "Commit " + event.id.shortHex(kShortIdLength) + " is not in the current history scope");
    }
    m_pendingReveal.reset();
}

bool HistoryPanel::revealExpand(const core::RevealEvent& event)
{
    if (event.hiddenBy.isNull() || m_revealExpands >= kMaxRevealExpands)
        return false;
    const core::HistoryRow* merge = row(event.hiddenBy);
    const bool expanded = std::find(m_toggledMerges.begin(), m_toggledMerges.end(), event.hiddenBy) != m_toggledMerges.end();
    // An expanded merge that still hides the commit, or a merge with no row: the answer is from the walk before a
    // reload, which the new request follows. Expanding an expanded merge again would collapse it.
    const bool stale = expanded || !merge;
    if (stale ? !m_loading : !merge->collapsed)
        return false;
    ++m_revealExpands;
    if (!stale)
        toggleMerge(event.hiddenBy);
    // The request queues behind the reload and sees the walk with the merge expanded; a nested collapsed merge
    // is answered the same way.
    m_revealRequest = m_session.engine().revealCommit(event.id);
    return true;
}

void HistoryPanel::onSearch(const core::SearchEvent& event)
{
    if (event.request != m_searchRequest)
        return;
    m_matches.clear();
    for (const auto& id : event.matches)
        m_matches.insert(id);
    m_visibleDirty = true;
}

void HistoryPanel::reveal(const core::Oid& id)
{
    ++m_revealCalls;
    if (m_index.count(id)) {
        m_session.selectCommit(id);
        m_scrollToSelection = true;
        // Clear a filter that would hide it.
        if (!m_appliedFilter.empty() && !m_matches.count(id)) {
            m_filter.clear();
            m_appliedFilter.clear();
            m_visibleDirty = true;
        }
        return;
    }
    m_pendingReveal = id;
    m_revealExpands = 0;
    m_revealRequest = m_session.engine().revealCommit(id);
}

void HistoryPanel::showMore()
{
    m_limit += kPageSize;
    m_loading = true;
    m_session.engine().showMoreHistory(kPageSize);
}

void HistoryPanel::toggleRef(const std::string& fullName, bool only)
{
    if (only) {
        showOnlyRefs({fullName});
        return;
    }
    if (m_hidden.count(fullName))
        m_hidden.erase(fullName);
    else
        m_hidden.insert(fullName);
    storeHidden();
    reload();
}

void HistoryPanel::showOnlyRefs(const std::vector<std::string>& fullNames)
{
    m_hidden.clear();
    const auto& s = *m_snapshot;
    for (const auto& b : s.branches)
        m_hidden.insert("refs/heads/" + b.name);
    for (const auto& r : s.remoteBranches)
        m_hidden.insert("refs/remotes/" + r.name);
    for (const auto& t : s.tags)
        m_hidden.insert("refs/tags/" + t.name);
    for (const auto& k : s.kept)
        m_hidden.insert(gg::keep::refName(k.id.hex()));
    for (const auto& name : fullNames)
        m_hidden.erase(name);
    storeHidden();
    reload();
}

void HistoryPanel::showAllRefs()
{
    m_hidden.clear();
    storeHidden();
    reload();
}

void HistoryPanel::setRefsVisible(const std::vector<std::string>& fullNames, bool visible)
{
    for (const auto& name : fullNames) {
        if (visible)
            m_hidden.erase(name);
        else
            m_hidden.insert(name);
    }
    storeHidden();
    reload();
}

bool HistoryPanel::descendsFrom(const core::Oid& id, const core::Oid& ancestor) const
{
    // Cached: planDrop asks each frame, and for one commit it asks about every branch.
    if (m_descendsGen != m_rowsGen || m_descendsRows != m_rows.size()) {
        m_descends.clear();
        m_descendantsOf = {};
        m_childMap.clear();
        for (const auto& r : m_rows)
            for (const auto& p : r.parents)
                m_childMap[p].push_back(r.id);
        m_descendsGen = m_rowsGen;
        m_descendsRows = m_rows.size();
    }
    const std::string key = id.hex() + ancestor.hex();
    if (const auto it = m_descends.find(key); it != m_descends.end())
        return it->second;
    if (m_descendantsOf != ancestor) {
        m_descendantsOf = ancestor;
        m_descendants.clear();
        std::vector<core::Oid> todo{ancestor};
        while (!todo.empty()) {
            const auto children = m_childMap.find(todo.back());
            todo.pop_back();
            if (children == m_childMap.end())
                continue;
            for (const auto& c : children->second)
                if (m_descendants.insert(c).second)
                    todo.push_back(c);
        }
    }
    return m_descends[key] = m_descendants.count(id) != 0;
}

// The line from the tip that the worker picks (HEAD, else the first local branch that holds the commit) down
// to `commit`: every row on it has one parent. `through` must be on it. The worker refuses when this fails.
bool HistoryPanel::lineToTip(const core::Oid& commit, const core::Oid& through) const
{
    if (!m_snapshot)
        return false;
    // Cached like descendsFrom: planDrop asks each frame.
    if (m_lineGen != m_rowsGen || m_lineRows != m_rows.size() || m_lineSnap != m_snapshot.get()) {
        m_lineSnap = m_snapshot.get();
        m_lines.clear();
        m_lineGen = m_rowsGen;
        m_lineRows = m_rows.size();
    }
    const std::string key = commit.hex() + through.hex();
    if (const auto it = m_lines.find(key); it != m_lines.end())
        return it->second;
    return m_lines[key] = walkLineToTip(commit, through);
}

bool HistoryPanel::walkLineToTip(const core::Oid& commit, const core::Oid& through) const
{
    const auto holds = [&](const core::Oid& tip) { return tip == commit || descendsFrom(tip, commit); };
    core::Oid tip;
    if (!m_snapshot->headUnborn && holds(m_snapshot->head))
        tip = m_snapshot->head;
    else
        for (const auto& b : m_snapshot->branches)
            if (holds(b.target)) {
                tip = b.target;
                break;
            }
    if (tip.isNull())
        return false; // no tip: the line is the commit alone
    bool seen = false;
    for (core::Oid c = tip;; ) {
        seen = seen || c == through;
        if (c == commit)
            return seen;
        const auto* r = row(c);
        if (!r || r->parents.size() != 1)
            return false;
        c = r->parents.front();
    }
}

// The worker's rule for a reorder: both commits lie on one first-parent line, and the line from a tip to the
// younger commit has no merge. The tip search takes the branches in snapshot order, as the worker takes the references.
bool HistoryPanel::onOneLine(const core::Oid& a, const core::Oid& b) const
{
    const bool aYounger = descendsFrom(a, b);
    if (!aYounger && !descendsFrom(b, a))
        return false;
    const core::Oid& older = aYounger ? b : a;
    const core::Oid& younger = aYounger ? a : b;
    return lineToTip(younger, younger) && lineToTip(older, younger);
}

void HistoryPanel::toggleMerge(const core::Oid& id)
{
    auto it = std::find(m_toggledMerges.begin(), m_toggledMerges.end(), id);
    if (it == m_toggledMerges.end())
        m_toggledMerges.push_back(id);
    else
        m_toggledMerges.erase(it);
    reload();
}

const core::HistoryRow* HistoryPanel::row(const core::Oid& id) const
{
    auto it = m_index.find(id);
    return it == m_index.end() ? nullptr : &m_rows[static_cast<size_t>(it->second)];
}

std::vector<core::Oid> HistoryPanel::visibleIds() const
{
    std::vector<core::Oid> ids;
    for (int i : visibleIndexes())
        ids.push_back(m_rows[static_cast<size_t>(i)].id);
    return ids;
}

std::optional<HistoryPanel::CommitPair> HistoryPanel::selectedPair() const
{
    const Selection& sel = m_session.selection();
    if (sel.kind != SelKind::Commit || m_extra.size() != 1 || m_extra.front() == sel.id)
        return std::nullopt;
    // The order of all loaded rows (a filter or a collapsed merge does not change it); a commit that is not loaded
    // (a reload rewrote it) is no pair.
    const auto first = m_index.find(sel.id);
    const auto second = m_index.find(m_extra.front());
    if (first == m_index.end() || second == m_index.end())
        return std::nullopt;
    CommitPair pair{m_extra.front(), sel.id};
    if (first->second > second->second)
        std::swap(pair.older, pair.newer); // the primary commit is lower in the list
    return pair;
}

std::vector<int> HistoryPanel::visibleIndexes() const
{
    std::vector<int> out;
    if (conflictedOnly()) {
        for (size_t i = 0; i < m_rows.size(); ++i)
            if (m_rows[i].conflicted && (m_appliedFilter.empty() || m_matches.count(m_rows[i].id)))
                out.push_back(static_cast<int>(i));
        return out;
    }
    if (m_appliedFilter.empty()) {
        out.resize(m_rows.size());
        for (size_t i = 0; i < m_rows.size(); ++i)
            out[i] = static_cast<int>(i);
        return out;
    }
    for (size_t i = 0; i < m_rows.size(); ++i)
        if (m_matches.count(m_rows[i].id))
            out.push_back(static_cast<int>(i));
    return out;
}

// Moves the branch to the commit. A branch that another worktree has checked out goes through the Move branch
// dialog, which warns that the working tree of that worktree does not follow.
void HistoryPanel::moveBranchHere(const core::BranchInfo& branch, const std::string& commit)
{
    if (branch.worktree.empty())
        m_session.actions().moveBranch(branch.name, commit);
    else
        m_session.showMoveBranchDialog(branch.name, commit);
}

// The tip that an Alt drop of the commit `id` rebases; a commit that a reload removed has none.
RebaseSource HistoryPanel::sourceRebase(const core::Oid& id) const
{
    const core::HistoryRow* from = row(id);
    return from ? rebaseSource(m_session, *from) : RebaseSource{{}, {}, "The commit is gone.", {}};
}

// The one decision for a drop of the commit `source` on `zone` of `row` (display index `index`): the gaps
// reorder, the middle follows the modifiers. A gap next to the dragged row is where the commit already is.
// The rebase source can scan the loaded rows. This scan runs only while Alt is held (the tooltip pill uses it too).
HistoryPanel::DropPlan HistoryPanel::planDrop(bool free, const core::Oid& source, const core::HistoryRow& row, int index, DropZone zone) const
{
    DropPlan plan;
    if (!free) {
        plan.act = DropAct::Busy;
        plan.hint = "Wait: another task runs";
        return plan;
    }
    const auto at = [&](int i) -> const core::HistoryRow* {
        return i >= 0 && i < static_cast<int>(m_visible.size()) ? &m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(i)])] : nullptr;
    };
    // With a filter the display neighbours skip rows: the full history order gives the true neighbours.
    const int full = index >= 0 && index < static_cast<int>(m_visible.size()) ? m_visible[static_cast<size_t>(index)] : -1;
    const auto near = [&](int d) -> const core::HistoryRow* {
        if (m_appliedFilter.empty() || full < 0)
            return at(index + d);
        const int i = full + d;
        return i >= 0 && i < static_cast<int>(m_rows.size()) ? &m_rows[static_cast<size_t>(i)] : nullptr;
    };
    const core::HistoryRow* above = near(-1);
    const core::HistoryRow* below = near(1);
    if (source == row.id || (zone == DropZone::Top && above && above->id == source)
        || (zone == DropZone::Bottom && below && below->id == source))
        return plan; // act None, no hint
    const ImGuiIO& io = ImGui::GetIO();
    const core::HistoryRow* from = this->row(source);
    if (!from)
        return plan;
    // The worker refuses these drops: a squash needs one parent and an ancestor target, a move needs one line.
    const bool squash = io.KeyCtrl && !io.KeyShift && zone == DropZone::Middle;
    const bool reorder = zone != DropZone::Middle || io.KeyShift;
    if (squash ? from->parents.size() != 1 || !descendsFrom(source, row.id) : reorder && !onOneLine(source, row.id))
        return plan;
    // "Between" is true only when the neighbour is the direct child (above) or parent (below) of the row.
    const auto has = [](const core::HistoryRow& c, const core::Oid& p) {
        return std::find(c.parents.begin(), c.parents.end(), p) != c.parents.end();
    };
    if (zone == DropZone::Top) {
        plan.act = DropAct::ReorderAbove;
        plan.hint = !above ? "Move above " + row.shortId + " (new tip)"
            : has(*above, row.id) ? "Move between " + above->shortId + " and " + row.shortId : "Move after " + row.shortId;
    } else if (zone == DropZone::Bottom) {
        plan.act = DropAct::ReorderBelow;
        plan.hint = below && has(row, below->id) ? "Move between " + row.shortId + " and " + below->shortId : "Move below " + row.shortId;
    } else if (io.KeyCtrl && io.KeyShift) {
        plan.act = DropAct::MoveBefore;
        plan.hint = "Move before " + row.shortId;
    } else if (io.KeyShift) {
        plan.act = DropAct::MoveAfter;
        plan.hint = "Move after " + row.shortId;
    } else if (io.KeyCtrl) {
        plan.act = DropAct::Squash;
        plan.hint = "Squash into " + row.shortId;
    } else {
        if (io.KeyAlt) {
            plan.rebase = sourceRebase(source);
            // A commit without a branch is a tip only when it has a descendant. While the engine has not answered,
            // the chooser opens: the worker refuses a rebase of a commit that no branch holds.
            const bool unknown = plan.rebase.branch.empty() && m_session.history().childrenOf(source).empty()
                && !m_session.descendants(source);
            if (plan.rebase.why.empty() && plan.rebase.choices.empty() && !unknown) {
                plan.act = DropAct::Rebase;
                plan.hint = "Rebase onto " + row.shortId;
                return plan;
            }
        }
        plan.act = DropAct::Chooser;
        plan.hint = "Choose an action for " + row.shortId;
        if (!io.KeyAlt)
            plan.hint += "\nCtrl: squash | Alt: rebase | Shift: move after | Ctrl+Shift: move before";
    }
    return plan;
}

void HistoryPanel::dragAndDrop(const core::HistoryRow& row, int index)
{
    // Source: the commit, or a branch when the drag starts on its badge.
    if (beginOpaqueDragSource()) {
        const ImVec2 start = ImGui::GetIO().MouseClickedPos[0];
        std::string branch;
        const std::string* tag = nullptr; // points into m_rowBadges: no copy
        for (const auto& badge : m_rowBadges)
            if (badge.rect.Contains(start)) {
                if (badge.kind == core::RefKind::LocalBranch)
                    branch = badge.name;
                else if (badge.kind == core::RefKind::Tag)
                    tag = &badge.name;
            }
        if (!branch.empty())
            ImGui::SetDragDropPayload("GG_BRANCH", branch.data(), branch.size()); // a drop moves, merges or rebases: a menu asks
        else if (tag)
            ImGui::SetDragDropPayload("GG_TAG", tag->data(), tag->size()); // a drop moves the tag
        else {
            const std::string hex = row.id.hex();
            ImGui::SetDragDropPayload("GG_COMMIT", hex.data(), hex.size());
        }
        // The same preview for both drags. A branch drag shows the pill of the dragged branch. A commit drag shows
        // the branch that an Alt drop rebases (the same rule as the commit menu).
        std::string pill = branch;
        if (tag) {
            ImGui::TextUnformatted(tag->c_str());
            ImGui::SameLine();
        } else if (pill.empty()) {
            m_session.requestDescendants(row.id);
            pill = rebaseSource(m_session, row).branch;
        }
        if (!pill.empty()) {
            drawBranchPill(pill);
            ImGui::SameLine();
        }
        ImGui::Text("%s %s", row.shortId.c_str(), fitText(std::string(firstLine(row.subject)), ImGui::GetFontSize() * 30).c_str());
        // What a drop does now (set by the target of the last frame); one or two lines.
        if (!m_dropHint.empty())
            ImGui::TextDisabled("%s", m_dropHint.c_str());
        ImGui::EndDragDropSource();
    }
    // Only a drag has a target. The checks below need no work outside a drag.
    if (!ImGui::GetDragDropPayload()) {
        m_dropHint.clear();
        m_dropHintNext.clear();
        return;
    }
    // The target is the whole table row, with the cell padding. The Selectable can be shorter than the row when
    // the row grows, and a drop in the padding between two rows must not be dead. The rows touch each other,
    // so a gap has the same Y for both rows. The row can be partly outside the table: only the visible part
    // takes a drop and shows the line.
    const ImGuiTable* table = ImGui::GetCurrentTable();
    const ImVec2 itemMin = ImGui::GetItemRectMin();
    const ImVec2 itemMax = ImGui::GetItemRectMax();
    ImRect rowRect(itemMin, itemMax);
    ImRect visible = rowRect;
    if (table) {
        // RowPosY2 grows when a cell ends: the item bottom is the other limit.
        rowRect.Min.y = std::min(table->RowPosY1, itemMin.y);
        rowRect.Max.y = std::max(table->RowPosY2, itemMax.y);
        visible = rowRect;
        visible.ClipWithFull(table->InnerClipRect);
    }
    // The cell clip rect of the first column would cut the target: the clip rect is the visible row for the drop.
    ImGui::PushClipRect(visible.Min, visible.Max, false);
    if (visible.GetWidth() <= 0.0f || visible.GetHeight() <= 0.0f || !ImGui::BeginDragDropTargetCustom(visible, ImGui::GetItemID())) {
        ImGui::PopClipRect();
        return;
    }
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    // The commit payload is peeked at: the zone under the mouse decides what a drop does and where the line is.
    const ImGuiDragDropFlags peek = ImGuiDragDropFlags_AcceptBeforeDelivery | ImGuiDragDropFlags_AcceptNoDrawDefaultRect;
    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GG_COMMIT", peek)) {
        const core::Oid source = core::Oid::fromHex(std::string(static_cast<const char*>(p->Data), static_cast<size_t>(p->DataSize)));
        const ImVec2 rmin = rowRect.Min;
        const ImVec2 rmax = rowRect.Max;
        const float mouseY = ImGui::GetIO().MousePos.y;
        const float edge = std::max(5.0f, 0.25f * (rmax.y - rmin.y));
        const DropZone zone = mouseY < rmin.y + edge ? DropZone::Top : mouseY >= rmax.y - edge ? DropZone::Bottom : DropZone::Middle;
        const DropPlan plan = planDrop(free, source, row, index, zone);
        m_dropHintNext = plan.hint;
        if (plan.act != DropAct::None && plan.act != DropAct::Busy) {
            const ImU32 blue = IM_COL32(100, 175, 255, 255);
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            dl->PushClipRect(visible.Min, visible.Max, false); // the line stays in the visible part of the table
            if (zone == DropZone::Middle)
                dl->AddRect(rmin, rmax, blue, 0.0f, 0, 2.0f);
            else {
                const float y = zone == DropZone::Top ? rmin.y : rmax.y;
                dl->AddLine(ImVec2(rmin.x, y), ImVec2(rmax.x, y), blue, 3.0f);
            }
            dl->PopClipRect();
            if (p->IsDelivery()) {
                switch (plan.act) {
                case DropAct::ReorderAbove:
                case DropAct::MoveAfter: actions.reorder(source, row.id, true, false); break;
                case DropAct::ReorderBelow:
                case DropAct::MoveBefore: actions.reorder(source, row.id, false, false); break;
                case DropAct::Squash: actions.squash(source, row.id.hex(), true); break;
                case DropAct::Rebase: actions.rebaseTipOnto(plan.rebase.rev, row.id.hex()); break;
                case DropAct::Chooser:
                    m_pendingDrop = std::make_pair(source, row.id);
                    m_openChooser = true;
                    break;
                case DropAct::None:
                case DropAct::Busy: break;
                }
            }
        }
    }
    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GG_BRANCH", peek)) {
        const std::string branch(static_cast<const char*>(p->Data), static_cast<size_t>(p->DataSize));
        const auto* info = m_snapshot->findBranch(branch);
        // On its own commit there is nothing to do. Shift moves the branch; otherwise the menu asks.
        const bool act = free && info && info->target != row.id;
        const bool shift = ImGui::GetIO().KeyShift;
        if (!free)
            m_dropHintNext = "Wait: another task runs";
        else if (!act)
            m_dropHintNext.clear();
        else if (shift)
            m_dropHintNext = "Move " + branch + " to " + row.shortId;
        else
            m_dropHintNext = "Choose an action for " + branch + " on " + row.shortId + "\nShift: move the branch";
        if (act) {
            const ImU32 blue = IM_COL32(100, 175, 255, 255);
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            dl->PushClipRect(visible.Min, visible.Max, false); // the frame stays in the visible part of the table
            dl->AddRect(rowRect.Min, rowRect.Max, blue, 0.0f, 0, 2.0f);
            dl->PopClipRect();
        }
        if (act && p->IsDelivery()) {
            if (shift) {
                moveBranchHere(*info, row.id.hex());
            } else {
                // The target: the local branch of the badge under the mouse, else the only local branch of the row.
                std::string target;
                const ImVec2 mouse = ImGui::GetIO().MousePos;
                for (const auto& badge : m_rowBadges)
                    if (badge.kind == core::RefKind::LocalBranch && badge.rect.Contains(mouse))
                        target = badge.name;
                if (target.empty()) {
                    int count = 0;
                    for (const auto& ref : row.refs)
                        if (ref.kind == core::RefKind::LocalBranch) {
                            target = ref.name;
                            ++count;
                        }
                    if (count != 1)
                        target.clear();
                }
                m_branchDrop = BranchDrop{branch, row.id, target};
                m_openBranchDrop = true;
            }
        }
    }
    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GG_TAG", peek)) {
        const std::string_view tag(static_cast<const char*>(p->Data), static_cast<size_t>(p->DataSize)); // no copy
        const auto it = std::find_if(m_snapshot->tags.begin(), m_snapshot->tags.end(), [&](const auto& t) { return t.name == tag; });
        // On its own commit there is nothing to do.
        const bool act = free && it != m_snapshot->tags.end() && it->target != row.id;
        if (!free)
            m_dropHintNext = "Wait: another task runs";
        else if (!act)
            m_dropHintNext.clear();
        else {
            // A stack buffer; a name that does not fit takes the heap.
            char buf[256];
            const int n = std::snprintf(buf, sizeof buf, "Move tag %.*s to %s", static_cast<int>(tag.size()), tag.data(), row.shortId.c_str());
            if (n >= 0 && n < static_cast<int>(sizeof buf))
                m_dropHintNext.assign(buf, static_cast<size_t>(n));
            else
                m_dropHintNext = "Move tag " + std::string(tag) + " to " + row.shortId;
        }
        if (act) {
            ImDrawList* dl = ImGui::GetForegroundDrawList();
            dl->PushClipRect(visible.Min, visible.Max, false); // the frame stays in the visible part of the table
            dl->AddRect(rowRect.Min, rowRect.Max, IM_COL32(100, 175, 255, 255), 0.0f, 0, 2.0f);
            dl->PopClipRect();
        }
        if (act && p->IsDelivery()) {
            // A tag that a remote has: the move rewrites it, so a dialog asks first.
            const auto remote = std::lower_bound(m_loadedRemoteTags.begin(), m_loadedRemoteTags.end(), tag,
                [](const std::string& a, std::string_view b) { return std::string_view(a) < b; });
            if (remote != m_loadedRemoteTags.end() && *remote == tag)
                m_session.showMoveTagDialog(std::string(tag), row.id.hex());
            else
                actions.moveTag(std::string(tag), row.id.hex());
        }
    }
    if (const ImGuiPayload* p = ImGui::AcceptDragDropPayload("GG_FILES", ImGuiDragDropFlags_AcceptBeforeDelivery)) {
        // The source ("@<commit>" or a Changes group), then the paths.
        auto lines = gg::splitLines(std::string(static_cast<const char*>(p->Data), static_cast<size_t>(p->DataSize)));
        const std::string from = lines.front();
        lines.erase(lines.begin());
        std::erase(lines, std::string());
        const std::string files = std::to_string(lines.size()) + (lines.size() == 1 ? " file" : " files");
        if (from.rfind("@", 0) == 0) {
            // A commit's files: into its parent, its child or the checked-out commit.
            const core::Oid source = core::Oid::fromHex(from.substr(1));
            const auto* src = this->row(source);
            const bool toParent = src && !src->parents.empty() && src->parents.front() == row.id;
            const bool toChild = !row.parents.empty() && row.parents.front() == source;
            const bool toHead = row.id == m_snapshot->head;
            // A target with no action shows no hint.
            if (toParent || toChild || toHead)
                m_dropHintNext = free ? "Move " + files + " to " + (toParent ? "parent " : toChild ? "child " : "HEAD ") + row.shortId
                                      : "Wait: another task runs";
            else
                m_dropHintNext.clear();
            if (p->IsDelivery() && free) {
                if (toParent)
                    actions.moveChanges(source, Actions::MoveTo::Parent, lines, {});
                else if (toChild)
                    actions.moveChanges(source, Actions::MoveTo::Child, lines, {});
                else if (toHead)
                    actions.moveChanges(source, Actions::MoveTo::Active, lines, {});
                else
                    m_session.app().notify(App::Notice::Warning, "Move changes",
                        "Drop a commit's files on its parent, its child or the checked-out commit.");
            }
        } else {
            m_dropHintNext = free ? "Absorb " + files + " into " + row.shortId : "Wait: another task runs";
            if (p->IsDelivery() && free)
                actions.absorb(row.id, lines); // working tree files folded into the commit
        }
    }
    ImGui::EndDragDropTarget();
    ImGui::PopClipRect();
}

// The menu of a badge's ref, the same items as the ref's row in its side panel. It is drawn here, outside the
// rows, so that it stays when its row scrolls out of view; the popup of each kind has its own ID.
void HistoryPanel::drawBadgeMenu()
{
    const char* id = "##badge_branch_menu";
    switch (m_badgeMenuKind) {
    case core::RefKind::LocalBranch: break;
    case core::RefKind::RemoteBranch: id = "##badge_rbranch_menu"; break;
    case core::RefKind::Tag: id = "##badge_tag_menu"; break;
    case core::RefKind::Stash: id = "##badge_stash_menu"; break;
    case core::RefKind::Worktree: id = "##badge_worktree_menu"; break;
    case core::RefKind::Keep: id = "##badge_kept_menu"; break;
    case core::RefKind::Head: return; // no menu: its click is the row's
    }
    if (m_openBadgeMenu) {
        ImGui::OpenPopup(id);
        m_openBadgeMenu = false;
    }
    if (!ImGui::BeginPopup(id))
        return;
    // The table runs with zero vertical item spacing; the menu uses the regular one.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, m_menuItemSpacing);
    const core::Snapshot& snap = *m_snapshot;
    const std::string& name = m_badgeMenuName;
    bool found = false;
    switch (m_badgeMenuKind) {
    case core::RefKind::LocalBranch:
        if (const auto* b = snap.findBranch(name)) {
            branchMenuItems(m_session, snap, *b, true);
            found = true;
        }
        break;
    case core::RefKind::RemoteBranch:
        for (const auto& r : snap.remoteBranches)
            if (r.name == name) {
                remoteBranchMenuItems(m_session, snap, r, true);
                found = true;
            }
        break;
    case core::RefKind::Tag:
        m_session.requestRemoteTagsIfStale(); // the Delete item offers the remotes that have the tag
        for (const auto& t : snap.tags)
            if (t.name == name) {
                tagMenuItems(m_session, snap, t);
                found = true;
            }
        break;
    case core::RefKind::Stash:
        for (const auto& s : snap.stashes)
            if ("stash@{" + std::to_string(s.index) + "}" == name) {
                stashMenuItems(m_session, s, IdSlot{});
                found = true;
            }
        break;
    case core::RefKind::Worktree:
        // The name and the commit the badge is on: the main worktree and a linked one in a folder "main" share a name.
        for (const auto& w : snap.worktrees)
            if (w.name == name && w.head == m_badgeMenuRow) {
                worktreeMenuItems(m_session, snap, w);
                found = true;
                break;
            }
        break;
    case core::RefKind::Keep:
        for (const auto& k : snap.kept)
            if (k.id.hex() == name) {
                keptMenuItems(m_session, k, snap.headDetached && snap.head == k.id, IdSlot{});
                found = true;
            }
        break;
    case core::RefKind::Head: break;
    }
    ImGui::PopStyleVar();
    if (!found) // the ref is gone (a reload)
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

namespace {

// A detached check out of a commit by a double click (a row without a branch, a tag badge): asks first.
void showDetachedCheckoutDialog(Session& session, const std::string& hex)
{
    Form f;
    f.title = "Checkout detached";
    f.message = "Check out the commit " + hex.substr(0, core::kShortIdLength) + ". HEAD becomes detached.";
    Session* s = &session;
    f.buttons.push_back({"Checkout", [s, hex](Form&) { s->actions().checkout(hex, true); }});
    f.buttons.push_back({"Cancel", {}});
    session.app().dialogs().open(std::move(f));
}

} // namespace

// What a double click does, on a row (`badge` null, or a badge that has no rule of its own: HEAD, stash,
// worktree, kept) or on a badge:
//  - local branch badge: checks out the branch;
//  - remote branch badge: checks out the local branch of its short name, else opens the Create branch dialog;
//  - tag badge: asks, then checks out its commit detached;
//  - row: the only local branch of the commit is checked out; several open the chooser (the branches and
//    "Detached"); none asks, then checks out detached.
// Nothing happens for a branch that is checked out already, for a commit that HEAD is on by a branch, for a
// commit without a local branch that HEAD is detached at, or while a task runs.
void HistoryPanel::checkoutOnDoubleClick(const core::HistoryRow& row, const BadgeRect* badge)
{
    auto& actions = m_session.actions();
    if (!actions.busy().empty())
        return;
    const core::Snapshot& snap = *m_snapshot;
    const std::string hex = row.id.hex();
    const bool headHere = snap.headDetached && snap.head == row.id;
    if (badge) {
        switch (badge->kind) {
        case core::RefKind::LocalBranch:
            if (const auto* b = snap.findBranch(badge->name); b && !b->isHead)
                actions.checkout(b->name, false);
            return;
        case core::RefKind::RemoteBranch:
            for (const auto& r : snap.remoteBranches)
                if (r.name == badge->name) {
                    const std::string shortName = r.name.substr(std::min(r.name.size(), r.remote.size() + 1));
                    if (const auto* b = snap.findBranch(shortName)) {
                        // The current branch is not switched to, so it does not move either.
                        if (!b->isHead)
                            actions.checkout(b->name, false, false, false, {}, r.name);
                    } else {
                        m_session.showCreateBranchDialog(r.name, shortName);
                    }
                    return;
                }
            return;
        case core::RefKind::Tag:
            if (!headHere)
                showDetachedCheckoutDialog(m_session, hex);
            return;
        default: break;
        }
    }
    std::vector<std::string> branches;
    for (const auto& b : snap.branches) {
        if (b.target != row.id)
            continue;
        if (b.isHead)
            return; // HEAD is on a branch of this commit
        branches.push_back(b.name);
    }
    if (branches.size() == 1) {
        actions.checkout(branches.front(), false);
    } else if (!branches.empty()) {
        m_chooserBranches = std::move(branches);
        m_chooserRow = row.id;
        m_openCheckoutChooser = true;
    } else if (!headHere) {
        showDetachedCheckoutDialog(m_session, hex);
    }
}

// The choice of a double click on a row with several branches. It is drawn outside the rows, like the badge menu.
void HistoryPanel::drawCheckoutChooser()
{
    // The menu items act on release: the popup waits for the release of the double click, so that it does not
    // check out a branch by the release of the click that opened it. A drag that starts with that click is a
    // drop, not a choice.
    if (ImGui::IsMouseDragging(ImGuiMouseButton_Left))
        m_openCheckoutChooser = false;
    if (m_openCheckoutChooser && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        ImGui::OpenPopup("##dblclick_checkout");
        m_openCheckoutChooser = false;
    }
    if (!ImGui::BeginPopup("##dblclick_checkout"))
        return;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, m_menuItemSpacing);
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    // The row or one of its branches is gone (a reload): the choice is stale.
    bool stale = row(m_chooserRow) == nullptr;
    for (const auto& b : m_chooserBranches)
        stale = stale || m_snapshot->findBranch(b) == nullptr;
    if (stale) {
        ImGui::CloseCurrentPopup();
    } else {
        for (const auto& b : m_chooserBranches)
            if (menuItem(ICON_MS_SWAP_HORIZ, b.c_str(), nullptr, false, free))
                actions.checkout(b, false);
        ImGui::Separator();
        if (menuItem(ICON_MS_SWAP_HORIZ, "Detached", nullptr, false, free))
            showDetachedCheckoutDialog(m_session, m_chooserRow.hex());
    }
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

void HistoryPanel::drawDropChooser()
{
    if (!m_pendingDrop)
        return;
    if (m_openChooser) {
        ImGui::OpenPopup("##dnd_chooser");
        m_openChooser = false;
    }
    if (!ImGui::BeginPopup("##dnd_chooser")) { // closed without a choice (Escape, a click elsewhere)
        m_pendingDrop.reset();
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, m_menuItemSpacing);
    const auto [source, target] = *m_pendingDrop;
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    // The tip that "Rebase onto" moves (the same rule as the commit menu); a commit that a reload removed has none.
    const RebaseSource rs = sourceRebase(source);
    // The tip to rebase: empty until the user picks (a detached HEAD that has branches on its commit offers each one).
    std::string tip;
    auto rebaseOnto = [&] {
        if (!rs.why.empty()) {
            disabledMenuItem(ICON_MS_LOW_PRIORITY, "Rebase onto", rs.why.c_str(), "Alt");
            return false;
        }
        if (rs.choices.empty()) {
            tip = rs.rev;
            return menuItem(ICON_MS_LOW_PRIORITY, "Rebase onto", "Alt", false, free);
        }
        for (const auto& choice : rs.choices)
            if (menuItem(ICON_MS_LOW_PRIORITY, ("Rebase onto: " + choice.label).c_str(), "Alt", false, free)) {
                tip = choice.rev;
                return true;
            }
        return false;
    };
    bool chosen = true;
    if (menuItem(ICON_MS_MOVE_UP, "Move before", "Ctrl+Shift", false, free))
        actions.reorder(source, target, false, false);
    else if (menuItem(ICON_MS_MOVE_DOWN, "Move after", "Shift", false, free))
        actions.reorder(source, target, true, false);
    else if (menuItem(ICON_MS_CONTENT_COPY, "Copy after", nullptr, false, free))
        actions.reorder(source, target, true, true);
    else if (menuItem(ICON_MS_JOIN_INNER, "Squash into", "Ctrl", false, free))
        actions.squash(source, target.hex(), true);
    else if (rebaseOnto())
        actions.rebaseTipOnto(tip, target.hex());
    else
        chosen = false;
    if (chosen) {
        m_pendingDrop.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

// The menu of a branch dropped on a row: merge it into the target, rebase it onto the target, or move it there.
void HistoryPanel::drawBranchDropChooser()
{
    if (!m_branchDrop)
        return;
    if (m_openBranchDrop) {
        ImGui::OpenPopup("##branch_drop_chooser");
        m_openBranchDrop = false;
    }
    if (!ImGui::BeginPopup("##branch_drop_chooser")) { // closed without a choice (Escape, a click elsewhere)
        m_branchDrop.reset();
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, m_menuItemSpacing);
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    const core::Snapshot& snap = *m_snapshot;
    const std::string& x = m_branchDrop->branch;
    const std::string& to = m_branchDrop->targetBranch;
    const auto* src = snap.findBranch(x);
    const auto* dst = to.empty() ? nullptr : snap.findBranch(to);
    const auto* targetRow = row(m_branchDrop->row);
    // The branch, the target branch or the row is gone (a reload): the choice is stale.
    if (!src || !targetRow || (!to.empty() && !dst)) {
        m_branchDrop.reset();
        ImGui::CloseCurrentPopup();
        ImGui::PopStyleVar();
        ImGui::EndPopup();
        return;
    }
    const std::string y = to.empty() ? targetRow->shortId : to;
    const std::string commit = m_branchDrop->row.hex();
    auto item = [&](const char* icon, const std::string& label, const char* shortcut, const std::string& reason) {
        if (!reason.empty()) {
            disabledMenuItem(icon, label.c_str(), reason.c_str(), shortcut);
            return false;
        }
        return menuItem(icon, label.c_str(), shortcut, false, free);
    };
    std::string mergeReason;
    if (!dst)
        mergeReason = "The target is not a branch.";
    else if (!dst->isHead || snap.headUnborn)
        mergeReason = y + " is not the current branch.";
    std::string rebaseReason;
    if (!src->worktree.empty())
        rebaseReason = x + " is checked out in the worktree " + src->worktree + ".";
    const std::string moveReason = src->target == m_branchDrop->row ? x + " is already there." : std::string();
    bool chosen = true;
    if (item(ICON_MS_MERGE, "Merge " + x + " into " + y + "###merge", nullptr, mergeReason))
        showMergeDialog(m_session, "refs/heads/" + x);
    else if (item(ICON_MS_LOW_PRIORITY, "Rebase " + x + " onto " + y + "###rebase", nullptr, rebaseReason))
        actions.rebaseTipOnto("refs/heads/" + x, dst ? "refs/heads/" + to : commit);
    else if (item(ICON_MS_SWAP_HORIZ, "Move " + x + " here###move", "Shift", moveReason))
        moveBranchHere(*src, commit);
    else
        chosen = false;
    if (chosen) {
        m_branchDrop.reset();
        ImGui::CloseCurrentPopup();
    }
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

namespace {

// A row's Selectable, stretched over the table's cell padding so that neighbouring rows' highlights
// (selected or hovered) meet without a gap: ImGui grows a Selectable by half the item spacing above
// and below, and the table keeps ItemSpacing.y at 0.
bool rowSelectable(const char* label, bool selected, ImGuiSelectableFlags flags)
{
    ImGui::PushStyleVarY(ImGuiStyleVar_ItemSpacing, ImGui::GetStyle().CellPadding.y * 2);
    const bool pressed = selectable(label, selected, flags);
    ImGui::PopStyleVar();
    return pressed;
}

} // namespace

void HistoryPanel::drawVirtualRow(const char* id, const char* label, SelKind kind, float laneWidth)
{
    ImGui::TableNextRow(ImGuiTableRowFlags_None, ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2);
    ImGui::TableSetColumnIndex(0);
    const ImVec2 cellStart = ImGui::GetCursorScreenPos();
    const Selection& sel = m_session.selection();
    const bool selected = sel.kind == kind;
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 0));
    const std::string sid = std::string(label) + "###" + id;
    // SelectOnNav: the nav cursor (arrows) and the selection are one thing; the cursor reaching a row selects it.
    if (rowSelectable(sid.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_SelectOnNav)
        && !(pressSource() == PressSource::NavActivate && selected)
        && !(pressSource() == PressSource::NavMove && (pressMods() & ImGuiMod_Shift))) { // Shift+arrow onto it only walks past
        m_extra.clear(); // the extra commits are not part of this selection (a Shift range would take them up)
        m_session.select(Selection{kind, {}, -1});
    }
    ImGui::PopStyleColor();
    if (kind == SelKind::WorkingTree && beginContextMenu("##wt_menu")) {
        // The table runs with zero vertical item spacing; the menu uses the regular one.
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, m_menuItemSpacing);
        auto& actions = m_session.actions();
        const bool free = actions.busy().empty();
        const bool dirty = m_hasWorktreeChanges;
        const bool unborn = m_snapshot->headUnborn;
        if (menuItem(ICON_MS_CHECK, "Commit...", nullptr, false, free))
            m_session.showCommitDialog();
        if (menuItem(ICON_MS_UNDO, "Discard changes...", nullptr, false, free && dirty && !unborn))
            m_session.showDiscardAllDialog();
        if (menuItem(ICON_MS_INVENTORY_2, "Stash changes...", nullptr, false, free && dirty && !unborn))
            m_session.showStashDialog();
        ImGui::Separator();
        if (menuItem(ICON_MS_ADD, "Stage all", nullptr, false, free && dirty))
            actions.stageAll();
        if (menuItem(ICON_MS_REMOVE, "Unstage all", nullptr, false, free && m_hasStaged))
            actions.unstageAll();
        ImGui::PopStyleVar();
        ImGui::EndPopup();
    }
    const ImU32 text = (kind == SelKind::WorkingTree && m_nativeConflicts) ? theme().palette().conflict : ImGui::GetColorU32(ImGuiCol_Text);
    if (!m_graphShown) {
        ImGui::SetCursorScreenPos(cellStart);
        ImGui::PushStyleColor(ImGuiCol_Text, text);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
        return;
    }
    // Node in lane 0 (hollow), dashed line hint toward HEAD.
    ImDrawList* dl = ImGui::GetWindowDrawList();
    // The HEAD lane (0) continues from here down to HEAD's row; the Index row sits on it.
    const float pad = ImGui::GetStyle().CellPadding.y;
    const ImVec2 min = ImGui::GetItemRectMin();
    const float h = ImGui::GetItemRectSize().y;
    const ImVec2 c(laneX(min.x, 0, laneWidth), min.y + h * 0.5f);
    const Palette& p = theme().palette();
    const ImU32 col = (kind == SelKind::WorkingTree && m_nativeConflicts) ? p.conflict : p.dim;
    const float r = graph::dotRadius(h);
    const float thickness = std::max(1.5f, ImGui::GetFontSize() * 0.12f);
    if (kind == SelKind::Index)
        dl->AddLine(ImVec2(c.x, min.y - pad), ImVec2(c.x, c.y - r), col, thickness);
    dl->AddCircle(c, r, col, 0, thickness);
    dl->AddLine(ImVec2(c.x, c.y + r), ImVec2(c.x, min.y + h + pad), col, thickness);
    if (m_graphColumn) {
        ImGui::TableSetColumnIndex(1);
    } else {
        // In the Description column: the text follows the node (lane 0).
        ImGui::SetCursorScreenPos(ImVec2(laneX(cellStart.x, 0, laneWidth) + laneWidth, cellStart.y));
    }
    ImGui::PushStyleColor(ImGuiCol_Text, text);
    ImGui::TextUnformatted(label);
    ImGui::PopStyleColor();
}

// A right click on a row outside the selection selects just that row; on a selected row it keeps the selection.
void HistoryPanel::selectForMenu(const core::HistoryRow& row)
{
    if (m_session.selection().kind != SelKind::Commit || (m_session.selection().id != row.id
            && std::find(m_extra.begin(), m_extra.end(), row.id) == m_extra.end())) {
        m_extra.clear();
        m_session.selectCommit(row.id);
    }
}

void HistoryPanel::applyFilter()
{
    // An expression without terms includes everything: treat it as no filter.
    m_appliedFilter = gg::FilterExpr(m_filter).empty() ? std::string() : m_filter;
    m_matches.clear();
    m_visibleDirty = true;
    if (!m_appliedFilter.empty())
        m_searchRequest = m_session.engine().searchHistory(m_appliedFilter);
}

void HistoryPanel::goToParent(core::Oid id)
{
    // Reveal expands a collapsed merge that hides the parent.
    m_session.revealCommit(id);
}

const std::vector<core::Oid>& HistoryPanel::childrenOf(const core::Oid& id)
{
    if (m_childrenGen != m_rowsGen || m_childrenRows != m_rows.size() || m_childrenOf != id) {
        m_children.clear();
        for (const auto& r : m_rows)
            if (std::find(r.parents.begin(), r.parents.end(), id) != r.parents.end())
                m_children.push_back(r.id);
        m_childrenOf = id;
        m_childrenRows = m_rows.size();
        m_childrenGen = m_rowsGen;
    }
    return m_children;
}

void HistoryPanel::drawGoToItems(const core::HistoryRow& from, bool single)
{
    // One commit is an item, more are a submenu with one item each (the drag tooltip's text).
    auto goTo = [&](const char* icon, const char* label, const std::vector<core::Oid>& ids, const char* none, bool parents) {
        auto go = [&](const core::Oid& id) {
            if (parents)
                goToParent(id);
            else
                m_session.revealCommit(id);
        };
        if (ids.size() > 1) {
            if (beginMenu(icon, label, single)) {
                for (const auto& id : ids) {
                    const core::HistoryRow* r = row(id);
                    std::string text = r ? r->shortId + " " + fitText(std::string(firstLine(r->subject)), ImGui::GetFontSize() * 30)
                                         : id.shortHex(core::kShortIdLength);
                    // The ID names the item: two parents may have the same text.
                    text += "###go_" + id.hex();
                    if (menuItem(icon, text.c_str()))
                        go(id);
                }
                ImGui::EndMenu();
            }
        } else if (menuItem(icon, label, nullptr, false, single && !ids.empty()))
            go(ids.front());
        if (!single)
            disabledHint(true, "Needs a single selected commit.");
        else
            disabledHint(ids.empty(), none);
    };
    static const std::vector<core::Oid> none;
    const std::vector<core::Oid>& children = single ? childrenOf(from.id) : none;
    // The newest commit is on top: the child item with the up arrow is above the parent item with the down arrow.
    goTo(ICON_MS_ARROW_UPWARD, "Go to child", children, "No child in the loaded history.", false);
    goTo(ICON_MS_ARROW_DOWNWARD, "Go to parent", from.parents, "The commit has no parent.", true);
}

void HistoryPanel::drawRowMenu(const core::HistoryRow& row)
{
    if (!beginContextMenu("##row_menu"))
        return;
    captureIdCopyClick(m_idSlot);
    // The table runs with zero vertical item spacing; the menu uses the regular one.
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, m_menuItemSpacing);
    selectForMenu(row);
    auto& actions = m_session.actions();
    const bool free = actions.busy().empty();
    const SelectionShape sel = selectionShape(m_session);
    const std::string hex = row.id.hex();
    const bool single = sel.single();
    std::vector<std::string> branchesHere;
    for (const auto& b : m_snapshot->branches)
        if (b.target == row.id)
            branchesHere.push_back(b.name);
    // "New" makes a commit on this one and checks it out detached; no branch moves.
    if (menuItem(ICON_MS_ADD, "New", "N", false, free && single))
        m_session.newCommitOn(row.id);
    if (!single)
        disabledHint(true, "Needs a single selected commit.");
    // Items acting on the row: disabled unless it is the only selected commit.
    auto needOne = [&] {
        if (!single)
            disabledHint(true, "Needs a single selected commit.");
    };
    if (beginMenu(ICON_MS_SWAP_HORIZ, "Check out", free && single)) {
        for (const auto& b : branchesHere)
            if (menuItem(ICON_MS_SWAP_HORIZ, b.c_str()))
                actions.checkout(b, false);
        if (!branchesHere.empty())
            ImGui::Separator();
        // Chosen by name: no confirmation (a double click on a row without a branch asks).
        if (menuItem(ICON_MS_SWAP_HORIZ, "Detached"))
            actions.checkout(hex, true);
        ImGui::EndMenu();
    }
    needOne();
    if (menuItem(ICON_MS_ADD, "Create branch...", nullptr, false, free && single))
        m_session.showCreateBranchDialog(hex);
    needOne();
    if (menuItem(ICON_MS_ADD, "Create tag...", nullptr, false, free && single))
        m_session.showCreateTagDialog(hex);
    needOne();
    std::vector<std::string> movable;
    for (const auto& b : m_snapshot->branches)
        if (b.target != row.id)
            movable.push_back(b.name);
    if (beginMenu(ICON_MS_DRIVE_FILE_MOVE, "Move branch", free && single && !movable.empty())) {
        for (const auto& name : movable)
            if (menuItem(ICON_MS_DRIVE_FILE_MOVE, name.c_str()))
                m_session.showMoveBranchDialog(name, hex);
        ImGui::EndMenu();
    }
    if (!single)
        disabledHint(true, "Needs a single selected commit.");
    else
        disabledHint(movable.empty(), "No other branch to move here.");
    ImGui::Separator();
    drawCommitIntegrateItems(m_session, row);
    if (menuItem(ICON_MS_LOW_PRIORITY, "Interactive rebase selection...", nullptr, false, free && sel.range()))
        openInteractiveRebaseSelection(m_session, sel.ids);
    disabledHint(!sel.range(), sel.count() < 2 ? "Needs two or more adjacent commits selected (Ctrl-click or Shift-click to add)."
                                               : "The selected commits are not adjacent (gaps between them).");
    ImGui::Separator();
    drawCommitPickItems(m_session, row);
    ImGui::Separator();
    drawCommitEditItems(m_session, row);
    ImGui::Separator();
    drawGoToItems(row, single);
    if (menuItem(ICON_MS_PERSON_SEARCH, "Filter by author", nullptr, false, single && !row.author.empty())) {
        m_filter = gg::FilterExpr::escape(row.author);
        applyFilter();
    }
    needOne();
    if (beginMenu(ICON_MS_CONTENT_COPY, "Copy", single)) {
        idCopyMenuItem(hex);
        if (menuItem(ICON_MS_CONTENT_COPY, "Full description")) {
            std::string text = hex + " " + row.subject + "\nAuthor: " + row.author + " <" + row.authorEmail
                + ">\nDate: " + core::formatTime(row.time, true);
            ImGui::SetClipboardText(text.c_str());
        }
        ImGui::EndMenu();
    }
    needOne();
    if (mergeToggle(row)) {
        if (menuItem(row.collapsed ? ICON_MS_UNFOLD_MORE : ICON_MS_UNFOLD_LESS, row.collapsed ? "Expand merged history" : "Collapse merged history",
                nullptr, false, single))
            toggleMerge(row.id);
        needOne();
    }
    ImGui::PopStyleVar();
    ImGui::EndPopup();
}

// Merge commits carry an icon before the subject: bright while the merged history is collapsed, dim
// once expanded; clicking it toggles that (where collapsing hides anything). Stashes are merge-shaped
// but already marked by their badge. The item is a button over the row's Selectable, so a click on
// it does not change the selection.
void HistoryPanel::drawMergeIcon(const core::HistoryRow& row)
{
    if (row.parents.size() < 2)
        return;
    for (const auto& ref : row.refs)
        if (ref.kind == core::RefKind::Stash)
            return;
    const bool toggle = mergeToggle(row);
    const Palette& p = theme().palette();
    const ImVec2 size = ImGui::CalcTextSize(ICON_MS_CALL_MERGE);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##merge_icon", size);
    const bool hovered = ImGui::IsItemHovered();
    if (ImGui::IsItemClicked() && toggle)
        toggleMerge(row.id);
    ImU32 color = row.collapsed ? ImGui::GetColorU32(ImGuiCol_Text, 0.75f)
                                : (p.dim & ~IM_COL32_A_MASK) | (static_cast<ImU32>(150) << IM_COL32_A_SHIFT);
    if (hovered)
        color = ImGui::GetColorU32(ImGuiCol_Text);
    ImGui::GetWindowDrawList()->AddText(pos, color, ICON_MS_CALL_MERGE);
    if (hovered && toggle)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (itemHoveredForTooltip() && !m_scrolling) {
        const size_t n = row.parents.size();
        if (!toggle)
            tooltip("Merge commit \xE2\x80\x94 %d parents", static_cast<int>(n));
        else if (row.collapsed)
            tooltip("Merge commit \xE2\x80\x94 %d parents; merged history collapsed (click to expand)", static_cast<int>(n));
        else
            tooltip("Merge commit \xE2\x80\x94 %d parents; merged history expanded (click to collapse)", static_cast<int>(n));
    }
    ImGui::SameLine(0, ImGui::GetStyle().ItemInnerSpacing.x);
}

// Selects the listed rows from the range anchor to `id`, both included: `id` becomes the primary commit, the
// others the extra selection. The anchor is the last click's row while it is still selected, else the primary
// commit (also when the anchor is not in the list); with no primary commit, or one that is not in the list,
// nothing is done and false returned.
bool HistoryPanel::selectRange(const core::Oid& id)
{
    const Selection& sel = m_session.selection();
    if (sel.kind != SelKind::Commit)
        return false;
    auto selected = [&](const core::Oid& o) { return sel.id == o || std::find(m_extra.begin(), m_extra.end(), o) != m_extra.end(); };
    auto indexOf = [&](const core::Oid& o) {
        for (size_t i = 0; i < m_visible.size(); ++i)
            if (m_rows[static_cast<size_t>(m_visible[i])].id == o)
                return static_cast<int>(i);
        return -1;
    };
    if (!m_rangeAnchor || !selected(*m_rangeAnchor) || indexOf(*m_rangeAnchor) < 0)
        m_rangeAnchor = sel.id; // no anchor, or one that is not selected or not in the list: the primary commit
    const int a = indexOf(*m_rangeAnchor);
    const int b = indexOf(id);
    if (a < 0 || b < 0)
        return false;
    m_extra.clear();
    for (int i = std::min(a, b); i <= std::max(a, b); ++i) {
        const core::Oid& rowId = m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(i)])].id;
        if (rowId != id)
            m_extra.push_back(rowId);
    }
    m_session.selectCommit(id);
    return true;
}

bool HistoryPanel::refShown(const core::RefBadge& ref) const
{
    if (ref.kind == core::RefKind::Stash && !m_session.app().settings().data().historyShowStashes)
        return false;
    // A hidden ref loses its badge even where other refs keep the commit in view.
    switch (ref.kind) {
    case core::RefKind::LocalBranch: return refVisible("refs/heads/" + ref.name);
    case core::RefKind::RemoteBranch: return refVisible("refs/remotes/" + ref.name);
    case core::RefKind::Tag: return refVisible("refs/tags/" + ref.name);
    case core::RefKind::Keep: return refVisible(gg::keep::refName(ref.name));
    case core::RefKind::Head:
    case core::RefKind::Worktree:
    case core::RefKind::Stash: break;
    }
    return true;
}

std::vector<RefPill> refPills(const std::vector<core::RefBadge>& refs,
    const std::function<bool(const core::RefBadge&)>& shown, const core::Snapshot& snap)
{
    std::vector<RefPill> pills;
    std::unordered_map<std::string, size_t> byShortName;
    for (const auto& ref : refs) {
        if (!shown(ref))
            continue;
        if (ref.kind == core::RefKind::LocalBranch) {
            byShortName[ref.name] = pills.size();
            pills.push_back({ref, ref.name, {}, true});
        } else if (ref.kind == core::RefKind::RemoteBranch && !ref.remote.empty()) {
            const std::string shortName = ref.name.substr(std::min(ref.name.size(), ref.remote.size() + 1));
            const auto found = byShortName.find(shortName);
            if (found != byShortName.end()) {
                pills[found->second].remotes.push_back(ref);
            } else {
                byShortName[shortName] = pills.size();
                pills.push_back({ref, shortName, {ref}, false});
            }
        } else {
            pills.push_back({ref, ref.name, {}, false});
        }
    }
    // A remote-only pill acts on the remote branch that the local branch of its short name tracks.
    for (auto& pill : pills) {
        if (pill.hasLocal || pill.remotes.size() < 2)
            continue;
        const auto* branch = snap.findBranch(pill.shortName);
        if (!branch)
            continue;
        for (const auto& remote : pill.remotes)
            if (remote.name == branch->upstream) {
                pill.target = remote;
                break;
            }
    }
    return pills;
}

// The byte of badgeLabel(pill, ...) where its "@remote" parts start (npos: nothing is dimmed).
// A pill with one remote shows its "@remote" part not dimmed; a pill with two or more dims them.
static size_t remotesOffset(const RefPill& pill, const std::string& label)
{
    if (pill.remotes.size() < 2)
        return std::string::npos;
    size_t tail = std::string("###badge_").size() + pill.target.name.size();
    for (const auto& r : pill.remotes)
        tail += 1 + r.remote.size();
    return label.size() - tail;
}

std::string HistoryPanel::badgeLabel(const RefPill& pill, bool full) const
{
    const core::RefBadge& ref = pill.target;
    const char* icon = "";
    switch (ref.kind) {
    case core::RefKind::LocalBranch: icon = ICON_MS_CALL_SPLIT; break;
    case core::RefKind::RemoteBranch: icon = ICON_MS_CLOUD_DOWNLOAD; break;
    case core::RefKind::Tag: icon = ICON_MS_SELL; break;
    case core::RefKind::Head: break;
    case core::RefKind::Worktree: icon = ICON_MS_FOLDER; break;
    case core::RefKind::Stash: icon = ICON_MS_INVENTORY_2; break;
    case core::RefKind::Keep: icon = ICON_MS_PUSH_PIN; break;
    }
    // A long name is shortened in the middle; the ID keeps the full name. A kept commit shows its short ID.
    // `full` (the tooltip) shows every name whole.
    const auto& settings = m_session.app().settings().data();
    // A worktree badge shows the custom name of the worktree when it has one.
    std::string name = pill.shortName;
    if (ref.kind == core::RefKind::Worktree) {
        const std::string custom = m_session.app().settings().worktreeName(m_session.repoStateKey(), ref.name);
        if (!custom.empty())
            name = custom;
    }
    std::string shown = name;
    if (!full)
        shown = ref.kind == core::RefKind::Keep
            ? pill.shortName.substr(0, core::kShortIdLength)
            : elideMiddle(name, settings.historyBadgePrefix, settings.historyBadgeSuffix);
    for (const auto& r : pill.remotes)
        shown += "@" + r.remote;
    return std::string(icon) + (icon[0] ? " " : "") + shown + "###badge_" + ref.name;
}

void HistoryPanel::drawBranchPill(const std::string& name) const
{
    const auto* info = m_snapshot->findBranch(name);
    const RefPill pill{{core::RefKind::LocalBranch, name, info && info->isHead, {}}, name, {}, true};
    drawRefBadge(pill.target, badgeLabel(pill, true));
}

void HistoryPanel::drawRefBadge(const core::RefBadge& ref, const std::string& label, size_t dimFrom) const
{
    const Palette& p = theme().palette();
    ImU32 color = p.branch;
    switch (ref.kind) {
    case core::RefKind::LocalBranch: color = ref.current ? p.branchCurrent : p.branch; break;
    case core::RefKind::RemoteBranch: color = p.remote; break;
    case core::RefKind::Tag: color = p.tag; break;
    case core::RefKind::Head: color = p.head; break;
    case core::RefKind::Worktree: color = p.worktree; break;
    case core::RefKind::Stash: color = p.stash; break;
    case core::RefKind::Keep: color = p.head; break;
    }
    drawBadge(label.c_str(), color, ref.current, dimFrom);
}

void HistoryPanel::drawRow(const core::HistoryRow& row, int index, float laneWidth)
{
    const Palette& p = theme().palette();
    // Fixed row pitch: the graph cell draws edge to edge, so no row may grow taller.
    const float rowHeight = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);
    ImGui::TableSetColumnIndex(0);
    const Selection& sel = m_session.selection();
    const bool extra = std::find(m_extra.begin(), m_extra.end(), row.id) != m_extra.end();
    const bool selected = (sel.kind == SelKind::Commit && sel.id == row.id) || extra;
    ImGui::PushID(row.id.hex().c_str());
    const ImVec2 cellStart = ImGui::GetCursorScreenPos();
    m_rowBadges = m_badgeRects[row.id]; // last frame's badges, for a drag or a right click now
    m_badgeRects[row.id].clear();
    m_rowTops.emplace_back(index, cellStart.y);
    const std::string label = row.shortId + " " + row.subject + "###row_" + row.id.hex();
    ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(0, 0, 0, 0));
    // SelectOnNav: the nav cursor (arrows) and the selection are one thing; the cursor reaching a row selects it.
    if (rowSelectable(label.c_str(), selected, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap | ImGuiSelectableFlags_SelectOnNav)) {
        const bool ctrl = ImGui::GetIO().KeyCtrl;
        const PressSource source = pressSource();
        const bool shift = (pressMods() & ImGuiMod_Shift) != 0;
        if (source == PressSource::NavActivate && !ctrl && !shift) {
            // Space / Enter on the cursor row keeps the selection (it is already selected after a cursor move).
            if (!selected) {
                m_extra.clear();
                m_session.selectCommit(row.id);
                m_rangeAnchor = row.id;
            }
        } else if (ctrl && !(sel.kind == SelKind::Commit && sel.id == row.id)) {
            // Ctrl-click / Ctrl+Space add (or remove) further commits; without a primary commit the row becomes it.
            if (sel.kind != SelKind::Commit) {
                m_extra.clear();
                m_session.selectCommit(row.id);
                m_rangeAnchor = row.id;
            } else if (extra) {
                m_extra.erase(std::find(m_extra.begin(), m_extra.end(), row.id));
            } else {
                m_extra.push_back(row.id);
                m_rangeAnchor = row.id;
            }
        } else if (shift && selectRange(row.id)) {
            // Shift-click / Shift+arrow: the rows from the anchor to this one (see selectRange).
        } else {
            m_extra.clear();
            m_session.selectCommit(row.id);
            m_rangeAnchor = row.id;
        }
    }
    ImGui::PopStyleColor();
    if (selected && m_scrollToSelection) {
        ImGui::SetScrollHereY(0.4f);
        m_scrollToSelection = false;
        // The selection was changed from outside (F7, reveal): the nav cursor goes with it, so the next
        // arrow moves relative to the new selection. Nav focus is taken only where the panel already has it
        // (not from a text field); elsewhere it is where focus resumes. The cursor's visibility is left alone.
        ImGuiContext& g = *ImGui::GetCurrentContext();
        ImGuiWindow* window = ImGui::GetCurrentWindow();
        // SetNavID stores the rect in g.NavWindow, which may be the root or another child (cursor on a header).
        if (g.NavWindow && g.NavWindow->RootWindow == window->RootWindow && !g.IO.WantTextInput)
            ImGui::SetNavID(ImGui::GetItemID(), ImGuiNavLayer_Main, g.CurrentFocusScopeId,
                ImGui::WindowRectAbsToRel(g.NavWindow, g.LastItemData.NavRect));
        window->NavLastIds[ImGuiNavLayer_Main] = ImGui::GetItemID();
        window->NavRectRel[ImGuiNavLayer_Main] = ImGui::WindowRectAbsToRel(window, g.LastItemData.NavRect);
        // Focusing the panel window (a reveal does) restores the root window's last id, not the scroll child's.
        ImGuiWindow* root = window->RootWindow;
        if (root != window) {
            root->NavLastIds[ImGuiNavLayer_Main] = ImGui::GetItemID();
            root->NavRectRel[ImGuiNavLayer_Main] = ImGui::WindowRectAbsToRel(root, g.LastItemData.NavRect);
        }
    }
    // One pill per branch (with its remotes of the same short name) and one for every other shown ref.
    const auto pills = refPills(row.refs, [this](const core::RefBadge& r) { return refShown(r); }, *m_snapshot);
    if (!m_scrolling && tooltipAllowed() && itemHoveredForTooltip())
        // The row's ID is its commit's, and a commit does not change: no revision.
        idTooltip(
            row.id.hex(),
            cachedTooltipText(ImGui::GetItemID(), 0,
                [&] { return row.author + " <" + row.authorEmail + ">\n" + core::formatTime(row.time, true); }),
            [&] {
                // Every ref the row shows, whole names (no elision), in the row's colors; wrapping onto more lines.
                bool first = true;
                for (const auto& pill : pills) {
                    const std::string full = badgeLabel(pill, true);
                    if (!first)
                        badgeSameLineIfFits(full.c_str());
                    first = false;
                    drawRefBadge(pill.target, full, remotesOffset(pill, full));
                }
            });
    // A double click checks out (not with Ctrl or Shift: those clicks select). Its first click selected the row:
    // a first click that closed a popup or a dialog, or that was on a row that a reload moved, does not count.
    if (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::GetIO().MouseClickedCount[ImGuiMouseButton_Left] == 1)
        m_firstClickRow = row.id;
    if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left) && m_firstClickRow == row.id
        && !ImGui::GetIO().KeyCtrl && !ImGui::GetIO().KeyShift) {
        m_firstClickRow.reset();
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        const BadgeRect* hit = nullptr;
        for (const auto& badge : m_rowBadges)
            if (badge.rect.Contains(mouse))
                hit = &badge;
        checkoutOnDoubleClick(row, hit);
    }
    dragAndDrop(row, index);
    // A right click on a badge selects the row and opens the menu of the badge's ref (drawBadgeMenu, after the
    // table) in place of the row's. Only the badges that have a menu: the HEAD badge shows the row's.
    bool badgeClick = false;
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Right) && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup)) {
        const ImVec2 mouse = ImGui::GetIO().MousePos;
        for (const auto& badge : m_rowBadges)
            if (badge.kind != core::RefKind::Head && badge.rect.Contains(mouse)) {
                badgeClick = true;
                selectForMenu(row);
                m_badgeMenuKind = badge.kind;
                m_badgeMenuName = badge.name;
                m_badgeMenuRow = row.id;
                m_openBadgeMenu = true;
            }
    }
    if (!badgeClick)
        drawRowMenu(row);
    if (m_graphShown)
        graph::drawCell(row, laneWidth, rowHeight, cellStart, row.id == m_session.snapshot()->head);

    if (m_graphColumn)
        ImGui::TableSetColumnIndex(1);
    else // the row's Selectable shares the first column
        ImGui::SetCursorScreenPos(ImVec2(cellStart.x + (m_graphShown ? graph::textOffset(row, laneWidth) : 0.0f), cellStart.y));
    m_idSlot = rowIdText(row.id.hex());
    for (const auto& pill : pills) {
        ImGui::SameLine();
        const std::string pillLabel = badgeLabel(pill, false);
        drawRefBadge(pill.target, pillLabel, remotesOffset(pill, pillLabel));
        // Only the part inside the column counts: a badge that does not fit is clipped, and its hidden part lies
        // under the cells to the right (a right click there is on the row).
        ImRect shownRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
        shownRect.ClipWithFull(ImGui::GetCurrentWindow()->ClipRect);
        if (shownRect.GetWidth() > 0 && shownRect.GetHeight() > 0) {
            m_badgeRects[row.id].push_back({shownRect, pill.target.kind, pill.target.name});
            // The pill under the mouse gets a 1 px outline on its edge, in the badge text color. It has the
            // size of the drawn pill (see drawBadge), so it does not change the layout.
            if (ImGui::IsWindowHovered() && shownRect.Contains(ImGui::GetIO().MousePos)) {
                const float rounding = ImGui::GetFontSize() * 0.25f;
                ImGui::GetWindowDrawList()->AddRect(ImVec2(shownRect.Min.x + 0.5f, shownRect.Min.y - 0.5f),
                    ImVec2(shownRect.Max.x - 0.5f, shownRect.Max.y + 0.5f), p.badgeText, rounding, 0, 1.0f);
            }
        }
    }
    ImGui::SameLine();
    drawMergeIcon(row);
    ImU32 textColor = ImGui::GetColorU32(ImGuiCol_Text);
    if (row.conflicted)
        textColor = p.conflict;
    else if (!row.published)
        textColor = p.unpublished;
    ImGui::PushStyleColor(ImGuiCol_Text, textColor);
    if (row.conflicted) {
        ImGui::TextUnformatted(ICON_MS_WARNING);
        ImGui::SameLine(0, 2);
    }
    if (row.subject.empty())
        ImGui::TextDisabled("(no description)");
    else
        textElided(row.subject, ("###desc_" + row.id.hex()).c_str(), false); // (the row has its tooltip)
    ImGui::PopStyleColor();

    ImGui::TableSetColumnIndex(column(2));
    ImGui::TextUnformatted(row.author.c_str());
    ImGui::TableSetColumnIndex(column(3));
    ImGui::TextUnformatted(core::formatTime(row.time).c_str());
    ImGui::PopID();
}

void HistoryPanel::restoreScrollAnchor(int virtualRows, float pitch)
{
    if (virtualRows != m_virtualRows)
        m_restoreAnchor = true;
    m_virtualRows = virtualRows;
    if (m_scrollToSelection) {
        // Scrolling to the selection wins.
        m_restoreAnchor = false;
        m_wantScroll.reset();
    }
    if (m_restoreAnchor && m_anchor) {
        std::unordered_map<core::Oid, size_t, core::OidHash> wanted;
        for (size_t k = 0; k < m_anchor->ids.size(); ++k)
            wanted.emplace(m_anchor->ids[k], k);
        size_t best = m_anchor->ids.size();
        int pos = -1;
        for (size_t i = 0; i < m_visible.size() && best > 0; ++i)
            if (auto it = wanted.find(m_rows[static_cast<size_t>(m_visible[i])].id); it != wanted.end() && it->second < best) {
                best = it->second;
                pos = static_cast<int>(i);
            }
        if (pos >= 0) {
            const int delta = virtualRows + pos - m_anchor->slots[best];
            m_wantScroll = std::max(0.0f, m_anchor->scrollY + static_cast<float>(delta) * pitch);
            m_wantScrollFrames = 0;
            m_restoreAnchor = false;
        } else if (!m_loading) {
            m_restoreAnchor = false; // gone: leave the scroll where it is
        }
    } else if (m_restoreAnchor && !m_loading) {
        m_restoreAnchor = false; // nothing was in view to anchor on: start capturing from here
    }
    if (m_wantScroll)
        ImGui::SetNextWindowScroll(ImVec2(-1.0f, *m_wantScroll));
}

void HistoryPanel::captureScrollAnchor(int virtualRows)
{
    ImGuiWindow* w = ImGui::GetCurrentWindow();
    if (m_wantScroll) {
        // Scrolling is clamped to last frame's content height: when rows were added the target
        // may be reached a frame later.
        if (std::abs(w->Scroll.y - *m_wantScroll) <= 0.5f || ++m_wantScrollFrames > 3)
            m_wantScroll.reset();
        return;
    }
    if (m_restoreAnchor)
        return; // still waiting for the anchored rows (a reload streams in)
    std::vector<std::pair<float, int>> inView; // (top, display index)
    const float top = w->InnerClipRect.Min.y + ImGui::TableGetHeaderRowHeight();
    for (const auto& [index, y] : m_rowTops)
        if (y >= top - 0.5f && y < w->InnerClipRect.Max.y)
            inView.emplace_back(y, index);
    std::sort(inView.begin(), inView.end());
    ScrollAnchor a;
    a.scrollY = w->Scroll.y;
    for (const auto& [y, index] : inView) {
        a.ids.push_back(m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(index)])].id);
        a.slots.push_back(virtualRows + index);
    }
    if (a.ids.empty())
        m_anchor.reset();
    else
        m_anchor = std::move(a);
}

void HistoryPanel::draw(bool* open)
{
    // Without a drag no hint stays, also when the panel was hidden during the last drag.
    if (!ImGui::GetDragDropPayload()) {
        m_dropHint.clear();
        m_dropHintNext.clear();
    }
    // Each first click forgets the row of the last one; the row under the mouse sets it again (see drawRow).
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && ImGui::GetIO().MouseClickedCount[ImGuiMouseButton_Left] == 1)
        m_firstClickRow.reset();
    if (!ImGui::Begin(panel::History, open)) {
        ImGui::End();
        return;
    }
    // Header: filter, toggles.
    // Wide enough for its hint, never wider than the panel; the toggles after it flow to the next line when short of room.
    const char* filterHint = ICON_MS_SEARCH " Filter: message, ID, author, branch, tag";
    ImGui::SetNextItemWidth(std::clamp(ImGui::CalcTextSize(filterHint).x + ImGui::GetStyle().FramePadding.x * 2.0f,
        std::min(ImGui::GetFontSize() * 8, ImGui::GetContentRegionAvail().x), ImGui::GetContentRegionAvail().x));
    bool filterChanged = ImGui::InputTextWithHint("##hist_filter", filterHint, &m_filter);
    filterChanged = acceptCommitDrop(m_filter) || filterChanged;
    if (filterChanged)
        applyFilter();
    if (itemHoveredForTooltip())
        tooltip("Comma separates terms. All terms must match. A leading - excludes a term. Use \\ before , or - to match it as text.");
    sameLineIfFits(buttonWidth(ICON_MS_MY_LOCATION, "HEAD"));
    ImGui::BeginDisabled(m_snapshot->head.isNull());
    if (smallButton(ICON_MS_MY_LOCATION, "HEAD##hist_head"))
        m_session.revealCommit(m_snapshot->head);
    ImGui::EndDisabled();
    if (itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("Go to the HEAD commit");
    if (firstClassOn()) {
        sameLineIfFits(checkboxWidth("Conflicted only"));
        bool only = conflictedOnly();
        if (ImGui::Checkbox("Conflicted only##hist_conflicted", &only)) {
            m_session.app().settings().data().historyConflictedOnly = only;
            Settings::markViewDirty();
            m_visibleDirty = true;
        }
    }
    sameLineIfFits(checkboxWidth("Stashes"));
    bool showStashes = m_session.app().settings().data().historyShowStashes;
    if (ImGui::Checkbox("Stashes##hist_stashes", &showStashes)) {
        m_session.app().settings().data().historyShowStashes = showStashes;
        Settings::markViewDirty();
    }
    if (!m_hidden.empty()) {
        sameLineIfFits(buttonWidth(ICON_MS_VISIBILITY, "Show all refs"));
        if (smallButton(ICON_MS_VISIBILITY, "Show all refs##hist_all"))
            showAllRefs();
    }
    if (m_loading) {
        ImGui::SameLine();
        spinner("##hist_loading", ImGui::GetFontSize() * 0.4f);
        ImGui::SameLine();
        ImGui::TextDisabled("Loading... %zu", m_rows.size());
    }

    if (const bool only = conflictedOnly(); only != m_lastConflictedOnly) { // the config arrived or changed
        m_lastConflictedOnly = only;
        m_visibleDirty = true;
    }
    if (m_visibleDirty) {
        m_visible = visibleIndexes();
        ++m_visibleGen;
        m_visibleDirty = false;
        m_restoreAnchor = true;
    }

    // Keyboard while the panel is focused (§4.2 keys).
    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) && !ImGui::GetIO().WantTextInput) {
        // Up / Down / Page / Home / End are ImGui's nav; the row Selectables (SelectOnNav) turn the cursor
        // reaching a row into the selection.
        const ImGuiIO& io = ImGui::GetIO();
        const Selection& sel = m_session.selection();
        const bool free = m_session.actions().busy().empty();
        // Up / Down follow the path of the selected commit in the graph; Alt+Up / Alt+Down take the next row.
        // Routed shortcuts own the keys: ImGui nav does not move and releasing Alt does not toggle the menu.
        // A flat list (filter) and the other chords (Shift, Ctrl) stay with ImGui nav.
        if (sel.kind == SelKind::Commit && m_appliedFilter.empty() && !conflictedOnly()) {
            constexpr ImGuiInputFlags keyFlags = ImGuiInputFlags_RouteFocused | ImGuiInputFlags_Repeat;
            // A chord without a target is not claimed: at the top row, ImGui nav goes on to the Index and
            // Working tree rows.
            int pos = -1;
            if (stepTarget(+1, true, pos) >= 0 && hotkey(ImGuiMod_Alt | ImGuiKey_DownArrow, keyFlags))
                selectStep(+1, true);
            else if (stepTarget(-1, true, pos) >= 0 && hotkey(ImGuiMod_Alt | ImGuiKey_UpArrow, keyFlags))
                selectStep(-1, true);
            else if ((stepTarget(+1, false, pos) >= 0 || (pos >= 0 && pos + 1 < static_cast<int>(m_visible.size())))
                     && hotkey(ImGuiKey_DownArrow, keyFlags))
                selectStep(+1, false);
            else if ((stepTarget(-1, false, pos) >= 0 || pos > 0) && hotkey(ImGuiKey_UpArrow, keyFlags))
                selectStep(-1, false);
        }
        if (ImGui::IsKeyPressed(ImGuiKey_F7, false))
            selectConflicted(io.KeyShift ? -1 : +1);
        // Squash (S) also takes a range of adjacent selected commits.
        if (sel.kind == SelKind::Commit && free && !m_extra.empty() && !io.KeyCtrl && !io.KeyShift && !io.KeyAlt
            && ImGui::IsKeyPressed(ImGuiKey_S, false))
            squashSelection(m_session);
        // The commit keys act on a single selected commit: the selection, not the nav cursor (after Ctrl+arrow
        // the cursor may be elsewhere).
        if (sel.kind == SelKind::Commit && free && !io.KeyCtrl && m_extra.empty()) {
            if (ImGui::IsKeyPressed(ImGuiKey_N, false) && !io.KeyAlt && !io.KeyShift)
                m_session.newCommitOn(sel.id);
            else if (ImGui::IsKeyPressed(ImGuiKey_E, false) && !io.KeyAlt && !io.KeyShift)
                m_session.actions().editCommit(sel.id);
            else if (const auto* r = row(sel.id))
                handleCommitEditKeys(m_session, *r);
        }
    }

    const float laneWidth = ImGui::GetFontSize() * 0.9f;
    m_graphShown = m_appliedFilter.empty() && !conflictedOnly();
    m_graphColumn = m_graphShown && !m_session.app().settings().data().historyGraphInDescription;
    const float graphWidth = std::min(inset(laneWidth) + laneWidth * static_cast<float>(std::max(1, m_maxLanes)) + laneWidth * 0.5f,
        ImGui::GetContentRegionAvail().x * 0.4f);
    const ImGuiTableFlags flags = ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_Resizable
        | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit;
    m_menuItemSpacing = ImGui::GetStyle().ItemSpacing;
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(m_menuItemSpacing.x, 0));
    const float pitch = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    const int virtualRows = !m_snapshot->bare ? (m_hasStaged ? 2 : 1) : 0;
    restoreScrollAnchor(virtualRows, pitch);
    // Nav-flattened: the table's scroll child is part of the panel's nav layer, so the arrows walk the rows.
    ImGuiContext& g = *ImGui::GetCurrentContext();
    g.NextWindowData.HasFlags |= ImGuiNextWindowDataFlags_HasChildFlags;
    g.NextWindowData.ChildFlags = ImGuiChildFlags_NavFlattened;
    if (ImGui::BeginTable(m_graphColumn ? "##hist_table" : m_graphShown ? "##hist_table_inline" : "##hist_table_filtered", m_graphColumn ? 4 : 3, flags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        if (m_graphColumn)
            ImGui::TableSetupColumn("##graph", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize, graphWidth);
        ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Author", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 9);
        ImGui::TableSetupColumn("Date", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFontSize() * 8);
        // The graph column follows the lane count (the table would otherwise keep its first or
        // saved width). Only before the first row (the layout is locked after that) and once the
        // table has been laid out (on its first frame the setup width applies).
        ImGuiTable* table = ImGui::GetCurrentTable();
        if (m_graphColumn && table->MinColumnWidth > 0.0f && std::abs(table->Columns[0].WidthRequest - graphWidth) > 0.5f)
            ImGui::TableSetColumnWidth(0, graphWidth);
        ImGui::TableHeadersRow();
        // Wheel, scrollbar or keyboard: any change of the scroll position this frame.
        const float scrollY = ImGui::GetScrollY();
        if (std::abs(scrollY - m_lastScrollY) > 0.5f)
            m_scrolledAt = ImGui::GetTime();
        m_lastScrollY = scrollY;
        m_scrolling = m_scrolledAt >= 0.0 && ImGui::GetTime() - m_scrolledAt < kScrollSettleSeconds;
        if (m_scrolling)
            requestAnimation();
        if (!m_snapshot->bare) {
            std::string wtLabel = "Working tree";
            if (m_nativeConflicts)
                wtLabel = std::string(ICON_MS_WARNING) + " Working tree (conflicts)";
            else if (!m_hasWorktreeChanges)
                wtLabel += " (clean)";
            drawVirtualRow("row_wt", wtLabel.c_str(), SelKind::WorkingTree, laneWidth);
            if (m_hasStaged)
                drawVirtualRow("row_index", "Index (staged)", SelKind::Index, laneWidth);
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(m_visible.size()));
        // Keep the selected row inside the clipper range so it can scroll into view.
        if (m_scrollToSelection && m_session.selection().kind == SelKind::Commit) {
            for (size_t i = 0; i < m_visible.size(); ++i)
                if (m_rows[static_cast<size_t>(m_visible[i])].id == m_session.selection().id) {
                    clipper.IncludeItemByIndex(static_cast<int>(i));
                    break;
                }
        }
        m_rowTops.clear();
        // The drag tooltip shows the hint that the target set in the last frame.
        m_dropHint = std::move(m_dropHintNext);
        m_dropHintNext.clear();
        while (clipper.Step()) {
            if (clipper.DisplayEnd - clipper.DisplayStart > 1) // a one-row range is a forced item (nav, test engine), not the view
                m_lastShownRow = static_cast<size_t>(m_visible[static_cast<size_t>(clipper.DisplayEnd - 1)]);
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i)
                drawRow(m_rows[static_cast<size_t>(m_visible[static_cast<size_t>(i)])], i, laneWidth);
        }
        if (m_truncated) {
            // The walk stops after a page: the last row loads the next one.
            ImGui::TableNextRow(ImGuiTableRowFlags_None, ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2);
            ImGui::TableSetColumnIndex(column(1));
            ImGui::BeginDisabled(m_loading);
            const std::string more = std::string(ICON_MS_EXPAND_MORE " Load more (") + std::to_string(m_rows.size())
                + " commits shown)###hist_load_more";
            if (rowSelectable(more.c_str(), false, ImGuiSelectableFlags_SpanAllColumns))
                showMore();
            ImGui::EndDisabled();
        }
        captureScrollAnchor(virtualRows);
        ImGui::EndTable();
        drawDropChooser();
        drawBranchDropChooser();
        drawBadgeMenu();
        drawCheckoutChooser();
        m_rowPitchOk = true;
        for (size_t k = 1; k < m_rowTops.size(); ++k)
            if (m_rowTops[k].first == m_rowTops[k - 1].first + 1
                && std::abs(m_rowTops[k].second - m_rowTops[k - 1].second - pitch) > 0.5f)
                m_rowPitchOk = false;
    } else {
        ImGui::GetCurrentContext()->NextWindowData.ClearFlags(); // the scroll was for the table
    }
    ImGui::PopStyleVar();
    ImGui::End();
}

} // namespace ggui
