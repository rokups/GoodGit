// History panel (§4.2).
#include "panels/CommitMenu.hpp"
#include "panels/Graph.hpp"
#include "panels/HistoryPanel.hpp"
#include "panels/InfoPanel.hpp"
#include "shell/App.hpp"
#include "shell/Session.hpp"
#include "shell/Widgets.hpp"
#include "tests/Harness.hpp"
#include <libgg/Keep.hpp>
#include "../core/History.hpp"
#include "util/Ui.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <set>

namespace ggtest {

namespace {

using ggui::core::Oid;

std::string rowRef(const std::string& hex) { return "//History/**/###row_" + hex; }

const ggui::core::HistoryRow* findRow(Scenario& s, const std::string& hex)
{
    return s.session()->history().row(Oid::fromHex(hex));
}

bool hasBadge(const ggui::core::HistoryRow* row, ggui::core::RefKind kind, const std::string& name)
{
    if (!row)
        return false;
    return std::any_of(row->refs.begin(), row->refs.end(),
        [&](const ggui::core::RefBadge& b) { return b.kind == kind && b.name == name; });
}

} // namespace

GG_TEST("history", "graph, rows, badges and short IDs")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(s.revParse(repo, "main")));
    const auto& rows = s.session()->history().rows();
    const auto all = gg::splitLines(s.gitOut(repo, {"rev-list", "--all", "--topo-order"}));
    GG_CHECK_EQ(rows.size(), all.size());
    std::set<std::string> seen;
    for (const auto& row : rows) {
        // Topological: every parent comes after its child.
        for (const auto& p : row.parents)
            GG_CHECK(!seen.count(p.hex()));
        seen.insert(row.id.hex());
        GG_CHECK_STR_EQ(row.shortId, row.id.hex().substr(0, 7));
        GG_CHECK_STR_EQ(row.subject, s.gitOut(repo, {"log", "-1", "--format=%s", row.id.hex()}));
        GG_CHECK_STR_EQ(row.author, "Test User");
        GG_CHECK_EQ(row.time, std::stoll(s.gitOut(repo, {"log", "-1", "--format=%at", row.id.hex()})));
    }
    // The merge commit has two parents and draws an edge into a second lane.
    const std::string mergeHex = s.revParse(repo, "main");
    const auto* merge = findRow(s, mergeHex);
    GG_REQUIRE(merge != nullptr);
    GG_CHECK_EQ(merge->parents.size(), static_cast<size_t>(2));
    const bool curve = std::any_of(merge->lines.begin(), merge->lines.end(),
        [](const ggui::core::GraphLine& l) { return l.fromPos == 1 && l.toPos == 2 && l.fromLane != l.toLane; });
    GG_CHECK(curve);
    const auto* feature = findRow(s, s.revParse(repo, "feature"));
    const auto* firstParent = findRow(s, s.revParse(repo, "main^1"));
    GG_REQUIRE(feature != nullptr && firstParent != nullptr);
    GG_CHECK(feature->lane != firstParent->lane);
    // Badges: current branch (outlined), other branches.
    GG_CHECK(hasBadge(merge, ggui::core::RefKind::LocalBranch, "main"));
    GG_CHECK(merge->refs.front().current);
    GG_CHECK(hasBadge(feature, ggui::core::RefKind::LocalBranch, "feature"));
    GG_CHECK(hasBadge(findRow(s, s.revParse(repo, "topic")), ggui::core::RefKind::LocalBranch, "topic"));
    // Rows and badges are real UI items.
    GG_CHECK(s.itemExists(rowRef(mergeHex).c_str()));
    GG_CHECK(s.itemExists(("//History/**/" + mergeHex + "/###badge_main").c_str()));
    GG_CHECK(s.itemText(rowRef(mergeHex).c_str()).rfind(merge->shortId + " Merge feature", 0) == 0);
}

GG_TEST("history", "any remote ref publishes a commit, the upstream of HEAD does not matter")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"switch", "-q", "-c", "b1", "origin/main"});
    s.git(repo, {"commit", "-q", "--allow-empty", "-m", "commit A"});
    const std::string a = s.revParse(repo, "HEAD");
    // Origin/b2 reaches A. The upstream of b1 is origin/main, which does not reach A.
    s.git(repo, {"push", "-q", "origin", "b1:b2"});
    s.git(repo, {"branch", "-q", "-u", "origin/main", "b1"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, a) != nullptr; }));
    GG_CHECK(findRow(s, a)->published);
    ctx->ItemClick(rowRef(a).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.session()->info().details() && s.session()->info().details()->id.hex() == a; }));
    GG_CHECK(s.session()->info().details()->published);
}

GG_TEST("history", "details panel and colour use any remote ref on a detached HEAD")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"switch", "-q", "-c", "b2", "origin/main"});
    s.git(repo, {"commit", "-q", "--allow-empty", "-m", "commit A"});
    const std::string a = s.revParse(repo, "HEAD");
    s.git(repo, {"push", "-q", "origin", "b2"});
    s.git(repo, {"switch", "-q", "--detach", "main"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, a) != nullptr; }));
    GG_CHECK(findRow(s, a)->published);
    ctx->ItemClick(rowRef(a).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.session()->info().details() && s.session()->info().details()->id.hex() == a; }));
    GG_CHECK(s.session()->info().details()->published);
}

GG_TEST("history", "published vs unpublished commits")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    GG_REQUIRE(s.openRepository(repo));
    const auto* local = findRow(s, s.revParse(repo, "main"));
    const auto* remote = findRow(s, s.revParse(repo, "origin/main"));
    const auto* shared = findRow(s, s.revParse(repo, "main~1"));
    GG_REQUIRE(local && remote && shared);
    GG_CHECK(!local->published);
    GG_CHECK(remote->published);
    GG_CHECK(shared->published);
    GG_CHECK(hasBadge(remote, ggui::core::RefKind::RemoteBranch, "origin/main"));
    for (const auto& b : remote->refs)
        if (b.kind == ggui::core::RefKind::RemoteBranch && b.name == "origin/main")
            GG_CHECK(b.remote == "origin");
    // Change information agrees.
    ctx->ItemClick(rowRef(local->id.hex()).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->info().details() && s.session()->info().details()->id == local->id; }));
    GG_CHECK(!s.session()->info().details()->published);
    ctx->ItemClick(rowRef(shared->id.hex()).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->info().details() && s.session()->info().details()->id == shared->id; }));
    GG_CHECK(s.session()->info().details()->published);
}

GG_TEST("history", "published by a remote tag")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string local = s.revParse(repo, "main");
    s.git(repo, {"tag", "pub-tag", local});
    GG_REQUIRE(s.openRepository(repo));
    const auto handle = gg::git2::openRepository(repo);
    const auto published = [&](const ggui::core::HistoryScope& scope) {
        ggui::core::HistoryState state;
        std::vector<ggui::core::HistoryRow> rows;
        ggui::core::historyStart(handle.get(), state, 1, scope, s.session()->snapshot(), 1000, gg::CancelToken::none(),
            [&](std::shared_ptr<ggui::core::HistoryBatch> b) { rows.insert(rows.end(), b->rows.begin(), b->rows.end()); });
        for (const auto& row : rows)
            if (row.id.hex() == local)
                return row.published;
        GG_CHECK(false); // the commit has no row
        return false;
    };
    GG_CHECK(!published({}));
    ggui::core::HistoryScope scope;
    scope.remoteTags = {"pub-tag"};
    GG_CHECK(published(scope));
}

GG_TEST("history", "Working tree menu items have the spacing of the commit menu")
{
    // The History table runs with zero vertical item spacing; the menus must not inherit it (GG-20).
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//History/**/###row_wt"); }));
    const std::string head = s.head(repo);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(head).c_str()); }));
    ctx->ItemClick(rowRef(head).c_str(), ImGuiMouseButton_Right);
    ctx->Yield(3);
    const float commitPitch = ctx->ItemInfo("//$FOCUSED/Check out").RectFull.Min.y - ctx->ItemInfo("//$FOCUSED/New").RectFull.Min.y;
    ctx->PopupCloseAll();
    ctx->Yield(3);
    ctx->ItemClick("//History/**/###row_wt", ImGuiMouseButton_Right);
    ctx->Yield(3);
    const auto commit = ctx->ItemInfo("//$FOCUSED/Commit...");
    const auto discard = ctx->ItemInfo("//$FOCUSED/Discard changes...");
    const auto stash = ctx->ItemInfo("//$FOCUSED/Stash changes...");
    const auto stage = ctx->ItemInfo("//$FOCUSED/Stage all");
    GG_REQUIRE(commit.ID != 0 && discard.ID != 0 && stash.ID != 0 && stage.ID != 0);
    GG_CHECK(commitPitch > ImGui::GetTextLineHeight());
    GG_CHECK(std::fabs((discard.RectFull.Min.y - commit.RectFull.Min.y) - commitPitch) < 0.5f);
    GG_CHECK(std::fabs((stash.RectFull.Min.y - discard.RectFull.Min.y) - commitPitch) < 0.5f);
    ctx->PopupCloseAll();
}

GG_TEST("history", "Working tree and Index rows")
{
    const fs::path repo = s.fixture(Recipe::WorkingChanges);
    GG_REQUIRE(s.openRepository(repo));
    GG_CHECK(s.itemExists("//History/**/###row_wt"));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && !s.session()->status()->staged.empty(); }));
    ctx->ItemClick("//History/**/###row_index");
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::Index);
    // Unstaging everything removes the Index row (the watcher notices the plain git step).
    s.git(repo, {"reset", "-q"});
    GG_CHECK(s.waitUntil([&] { return !s.itemExists("//History/**/###row_index"); }));
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
}

GG_TEST("history", "stash badges on base commits")
{
    const fs::path repo = s.fixture(Recipe::Stashes);
    GG_REQUIRE(s.openRepository(repo));
    const std::string base = s.revParse(repo, "stash@{0}^1");
    GG_CHECK(hasBadge(findRow(s, base), ggui::core::RefKind::Stash, "stash@{0}"));
    GG_CHECK(s.itemExists(("//History/**/" + base + "/###badge_stash@{0}").c_str()));
    ctx->ItemClick("//History/Stashes##hist_stashes");
    ctx->Yield(2);
    GG_CHECK(!s.itemExists(("//History/**/" + base + "/###badge_stash@{0}").c_str()));
    ctx->ItemClick("//History/Stashes##hist_stashes");
    ctx->Yield(2);
    GG_CHECK(s.itemExists(("//History/**/" + base + "/###badge_stash@{0}").c_str()));
}

GG_TEST("history", "scope follows the side panels: the menu item toggles, Ctrl shows only one, a hidden branch loses its badge, show and hide all")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    s.git(repo, {"branch", "alias", "main"});
    s.git(repo, {"checkout", "-q", "--orphan", "elsewhere"}); // an unborn branch: the checked-out branch cannot be hidden
    GG_REQUIRE(s.openRepository(repo));
    s.showPanel("Branches");
    const std::string topic = s.revParse(repo, "topic");
    const std::string mainTip = s.revParse(repo, "main");
    GG_CHECK(findRow(s, topic) != nullptr);
    // A click on the row itself changes nothing.
    ctx->ItemClick("//Branches/branch_topic/###branch_topic");
    ctx->Yield(3);
    GG_CHECK(s.session()->history().refVisible("refs/heads/topic"));
    // The menu item Hide in History hides the branch.
    s.toggleVisibility("//Branches/branch_topic/###branch_topic");
    GG_CHECK(s.waitUntil([&] { return findRow(s, topic) == nullptr && !s.session()->history().loading(); }));
    GG_CHECK(findRow(s, mainTip) != nullptr);
    // Again shows it.
    s.toggleVisibility("//Branches/branch_topic/###branch_topic");
    GG_CHECK(s.waitUntil([&] { return findRow(s, topic) != nullptr; }));
    // A hidden branch whose commit other refs keep in view loses its badge there.
    GG_CHECK(s.itemExists(("//History/**/" + mainTip + "/###badge_alias").c_str()));
    s.toggleVisibility("//Branches/branch_alias/###branch_alias");
    GG_CHECK(s.waitUntil([&] { return !s.session()->history().loading() && findRow(s, mainTip) != nullptr; }));
    ctx->Yield(2);
    GG_CHECK(!s.itemExists(("//History/**/" + mainTip + "/###badge_alias").c_str()));
    GG_CHECK(s.itemExists(("//History/**/" + mainTip + "/###badge_main").c_str()));
    s.toggleVisibility("//Branches/branch_alias/###branch_alias");
    // Ctrl-click: only this branch.
    s.toggleVisibility("//Branches/branch_feature/###branch_feature", true);
    GG_CHECK(s.waitUntil([&] { return findRow(s, mainTip) == nullptr && findRow(s, topic) == nullptr; }));
    GG_CHECK(findRow(s, s.revParse(repo, "feature")) != nullptr);
    ctx->ItemClick("//History/Show all refs##hist_all");
    GG_CHECK(s.waitUntil([&] { return findRow(s, mainTip) != nullptr && findRow(s, topic) != nullptr; }));
    // Hide all, then Show all, from the Branches panel.
    ctx->ItemClick("//Branches/###hide_all_branches");
    GG_CHECK(s.waitUntil([&] { return !s.session()->history().loading() && findRow(s, mainTip) == nullptr && findRow(s, topic) == nullptr; }));
    for (const char* b : {"main", "topic", "feature", "alias"})
        GG_CHECK(!s.session()->history().refVisible(std::string("refs/heads/") + b));
    ctx->ItemClick("//Branches/###show_all_branches");
    GG_CHECK(s.waitUntil([&] { return findRow(s, mainTip) != nullptr && findRow(s, topic) != nullptr; }));
    for (const char* b : {"main", "topic", "feature", "alias"})
        GG_CHECK(s.session()->history().refVisible(std::string("refs/heads/") + b));
}

GG_TEST("history", "row highlights span the whole row pitch: adjacent rows leave no gap")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    GG_REQUIRE(s.openRepository(repo));
    const std::string a = s.revParse(repo, "HEAD~1");
    const std::string b = s.revParse(repo, "HEAD~2");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(a).c_str()) && s.itemExists(rowRef(b).c_str()); }));
    // Select both rows, so the selection highlight covers them.
    ctx->ItemClick(rowRef(a).c_str());
    ctx->KeyDown(ImGuiMod_Ctrl);
    ctx->ItemClick(rowRef(b).c_str());
    ctx->KeyUp(ImGuiMod_Ctrl);
    ctx->Yield(3);
    const ImGuiTestItemInfo ia = ctx->ItemInfo(rowRef(a).c_str());
    const ImGuiTestItemInfo ib = ctx->ItemInfo(rowRef(b).c_str());
    GG_REQUIRE(ia.ID != 0 && ib.ID != 0);
    const float pitch = ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2;
    // The Selectable covers a full pitch (the row's cell padding included) and the next row starts
    // where this one ends.
    GG_CHECK(std::abs(ia.RectFull.GetHeight() - pitch) < 0.51f);
    GG_CHECK(std::abs(ib.RectFull.GetHeight() - pitch) < 0.51f);
    GG_CHECK(std::abs(ia.RectFull.Max.y - ib.RectFull.Min.y) < 0.51f);
}

GG_TEST("history", "filter expression: terms, negation, whitespace and empty")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(s.revParse(repo, "main")));
    auto& history = s.session()->history();
    const size_t total = history.rows().size();
    auto expectCount = [&](const char* text, size_t count) {
        ctx->ItemInputValue("//History/##hist_filter", text);
        const bool ok = s.waitUntil([&] { return history.visibleIds().size() == count; });
        if (!ok)
            ctx->LogError("filter '%s': %zu visible rows, expected %zu", text, history.visibleIds().size(), count);
        GG_CHECK(ok);
    };
    GG_REQUIRE(total == 7);
    expectCount("topic", 1);
    expectCount("base,topic", 0); // All terms must match.
    expectCount("topic,base", 0);
    expectCount("feature", 3);
    expectCount("feature,-merge", 2); // A term and a negated term.
    expectCount("-merge,feature", 2);
    expectCount("-topic", total - 1); // A single negated term includes all other commits.
    expectCount("-topic,-base", total - 2);
    expectCount("  Base ,  ", 1); // Whitespace and empty terms are ignored; case does not matter.
    expectCount(" TOPIC , - base ", 1);
    expectCount(",", total); // No term includes everything.
    GG_CHECK(s.waitUntil([&] { return history.graphShown(); })); // And it is not a filter: the graph stays.
    expectCount("-", total);
    GG_CHECK(s.waitUntil([&] { return history.graphShown(); }));
    expectCount("", total);
}

GG_TEST("history", "search by message, ID, branch and tag; no graph while filtering")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    s.git(repo, {"tag", "v-special", "feature~1"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(s.revParse(repo, "main")));
    auto& history = s.session()->history();
    auto expectOnly = [&](const char* text, const std::vector<std::string>& ids) {
        ctx->ItemInputValue("//History/##hist_filter", text);
        const bool ok = s.waitUntil([&] {
            const auto v = history.visibleIds();
            if (v.size() != ids.size())
                return false;
            for (size_t i = 0; i < ids.size(); ++i)
                if (v[i].hex() != ids[i])
                    return false;
            return true;
        });
        if (!ok)
            ctx->LogError("filter '%s': %zu visible rows", text, history.visibleIds().size());
        GG_CHECK(ok);
    };
    expectOnly("Feature 2", {s.revParse(repo, "feature")});
    expectOnly(s.revParse(repo, "topic").substr(0, 10).c_str(), {s.revParse(repo, "topic")});
    expectOnly("v-special", {s.revParse(repo, "feature~1")});
    expectOnly("topic", {s.revParse(repo, "topic")});
    // While filtering, the graph column is hidden; rows still read and select as usual.
    ctx->Yield(2);
    GG_CHECK(!history.graphShown());
    ImGuiTable* filtered = ImGui::TableFindByID(ctx->GetID("//History/##hist_table_filtered"));
    GG_CHECK(filtered != nullptr && filtered->ColumnsCount == 3);
    GG_CHECK(s.itemText(rowRef(s.revParse(repo, "topic")).c_str()).rfind(findRow(s, s.revParse(repo, "topic"))->shortId + " Topic", 0) == 0);
    ctx->ItemClick(rowRef(s.revParse(repo, "topic")).c_str());
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s.revParse(repo, "topic"));
    ctx->ItemInputValue("//History/##hist_filter", "");
    GG_CHECK(s.waitUntil([&] { return history.visibleIds().size() == history.rows().size(); }));
    ctx->Yield(2);
    GG_CHECK(history.graphShown());
    // "Conflicted only" is a filter too.
    ctx->ItemClick("//History/Conflicted only##hist_conflicted");
    ctx->Yield(2);
    GG_CHECK(!history.graphShown());
    ctx->ItemClick("//History/Conflicted only##hist_conflicted");
    ctx->Yield(2);
    GG_CHECK(history.graphShown());
}

GG_TEST("history", "graph in the description column: no graph column, text follows each row's own lanes")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(s.revParse(repo, "main")));
    auto& history = s.session()->history();
    ctx->Yield(2);
    GG_CHECK(history.graphColumnShown());
    ImGuiTable* separate = ImGui::TableFindByID(ctx->GetID("//History/##hist_table"));
    GG_CHECK(separate != nullptr && separate->ColumnsCount == 4);
    s.app.settings().data().historyGraphInDescription = true;
    ctx->Yield(3);
    GG_CHECK(history.graphShown());
    GG_CHECK(!history.graphColumnShown());
    ImGuiTable* inlined = ImGui::TableFindByID(ctx->GetID("//History/##hist_table_inline"));
    GG_CHECK(inlined != nullptr && inlined->ColumnsCount == 3);
    // The text of a row starts after that row's lanes: rows with fewer lanes start nearer.
    const float laneWidth = ImGui::GetFontSize() * 0.9f;
    float lo = 1e9f, hi = 0.0f;
    for (const auto& row : history.rows()) {
        const float offset = ggui::graph::textOffset(row, laneWidth);
        lo = std::min(lo, offset);
        hi = std::max(hi, offset);
    }
    GG_CHECK(lo < hi);
    s.app.settings().data().historyGraphInDescription = false;
    ctx->Yield(3);
    GG_CHECK(history.graphColumnShown());
}

GG_TEST("history", "merges start collapsed; expand and collapse merged history")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string f1 = s.revParse(repo, "feature~1");
    // Merged and deleted: its commits are only reachable through the merge. (A branch that still
    // points into the merged side keeps its commits shown.)
    s.git(repo, {"branch", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string merge = s.revParse(repo, "main");
    // Collapsed by default: the merged side (feature~1, feature) is hidden. The merge icon
    // toggles it.
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    GG_CHECK(findRow(s, merge)->collapsed);
    GG_CHECK(findRow(s, f1) == nullptr);
    GG_CHECK(s.waitUntil([&] { return findRow(s, merge)->collapsedCount == 2; }));
    ctx->ItemClick(("//History/**/" + merge + "/##merge_icon").c_str());
    GG_CHECK(s.waitUntil([&] { return findRow(s, f1) != nullptr && !findRow(s, merge)->collapsed; }));
    ctx->ItemClick(("//History/**/" + merge + "/##merge_icon").c_str());
    GG_CHECK(s.waitUntil([&] { return findRow(s, f1) == nullptr && findRow(s, merge) && findRow(s, merge)->collapsed; }));
    // Same through the context menu.
    s.contextMenu(rowRef(merge).c_str(), "Expand merged history");
    GG_CHECK(s.waitUntil([&] { return findRow(s, f1) != nullptr; }));
    s.contextMenu(rowRef(merge).c_str(), "Collapse merged history");
    GG_CHECK(s.waitUntil([&] { return findRow(s, f1) == nullptr; }));
}

GG_TEST("history", "the toggle of a merge that a rewrite removed is dropped after the reload")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string f1 = s.revParse(repo, "feature~1");
    s.git(repo, {"branch", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string merge = s.revParse(repo, "main");
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !history.loading(); }));
    ctx->ItemClick(("//History/**/" + merge + "/##merge_icon").c_str());
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, f1) != nullptr && !history.loading(); }));
    GG_CHECK_EQ(history.toggledMergeCount(), static_cast<size_t>(1));
    // The merge leaves the history: its toggle has no use any more.
    s.git(repo, {"reset", "-q", "--hard", f1});
    GG_CHECK(s.waitUntil([&] { return findRow(s, merge) == nullptr && !history.loading(); }));
    GG_CHECK(s.waitUntil([&] { return history.toggledMergeCount() == 0; }));
}

GG_TEST("history", "a merge offers collapse only when collapsing hides commits")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string merge = s.revParse(repo, "main");
    const std::string f2 = s.revParse(repo, "feature");
    const std::string f1 = s.revParse(repo, "feature~1");
    // The merged branch still exists: its commits stay in view, so the merge has nothing to hide.
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    GG_CHECK(!findRow(s, merge)->collapsed);
    GG_CHECK(!findRow(s, merge)->collapsible);
    GG_CHECK(findRow(s, f1) != nullptr && findRow(s, f2) != nullptr);
    // The icon still marks the merge, but toggles nothing; ordinary commits have none.
    GG_CHECK(s.itemExists(("//History/**/" + merge + "/##merge_icon").c_str()));
    GG_CHECK(!s.itemExists(("//History/**/" + f2 + "/##merge_icon").c_str()));
    ctx->ItemClick(("//History/**/" + merge + "/##merge_icon").c_str());
    ctx->Yield(2);
    GG_CHECK(!findRow(s, merge)->collapsed && findRow(s, f1) != nullptr);
    ctx->ItemClick(rowRef(merge).c_str(), ImGuiMouseButton_Right);
    GG_CHECK(!s.itemExists("//$FOCUSED/Collapse merged history"));
    GG_CHECK(!s.itemExists("//$FOCUSED/Expand merged history"));
    ctx->KeyPress(ImGuiKey_Escape);
    s.app.closeRepository();

    // Deleted, but an older commit on top of its tip keeps it in view; the walk only finds that
    // after the merge. Once History is complete the merge (0 hidden) offers no toggle either.
    s.git(repo, {"branch", "-D", "feature"});
    const long long f2Time = std::stoll(s.gitOut(repo, {"log", "-1", "--format=%ct", f2}));
    const std::string when = std::to_string(f2Time + 1) + " +0000";
    const std::string object = "tree " + s.revParse(repo, f2 + "^{tree}") + "\nparent " + f2 + "\nauthor Test User <test@example.com> "
        + when + "\ncommitter Test User <test@example.com> " + when + "\n\nKeep\n";
    const std::string keep = gg::trim(s.git(repo, {"hash-object", "-w", "-t", "commit", "--stdin"}, object).out);
    s.git(repo, {"update-ref", "refs/heads/keep", keep});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    GG_CHECK(findRow(s, f1) != nullptr && findRow(s, f2) != nullptr);
    GG_CHECK(findRow(s, merge)->collapsedCount == 0);
    GG_CHECK(s.itemExists(("//History/**/" + merge + "/##merge_icon").c_str()));
    ctx->ItemClick(rowRef(merge).c_str(), ImGuiMouseButton_Right);
    GG_CHECK(!s.itemExists("//$FOCUSED/Expand merged history"));
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("history", "expanding or collapsing a merge keeps the whole list in view while History reloads")
{
    const fs::path repo = s.largeFixture();
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 120.0f));
    std::string merge;
    for (const auto& row : history.rows())
        if (history.mergeToggle(row) && row.collapsed) {
            merge = row.id.hex();
            break;
        }
    GG_REQUIRE(!merge.empty());
    // Bring the merge into view (setup; the toggle below is clicked like a user).
    s.session()->revealCommit(ggui::core::Oid::fromHex(merge));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(("//History/**/" + merge + "/##merge_icon").c_str()); }));
    for (const char* step : {"expand", "collapse"}) {
        const size_t before = history.rows().size();
        GG_REQUIRE(before > 200); // more than the walk's first batch
        ctx->ItemClick(("//History/**/" + merge + "/##merge_icon").c_str());
        // Every frame until the reload ends shows at least as many rows as before (or the new list).
        size_t fewest = before;
        for (int frame = 0; frame < 2000 && (frame < 3 || history.loading()); ++frame) {
            fewest = std::min(fewest, history.rows().size());
            ctx->Yield();
        }
        const size_t after = history.rows().size();
        ctx->LogInfo("%s: %zu rows before, %zu after, fewest %zu", step, before, after, fewest);
        GG_CHECK(!history.loading());
        GG_CHECK(fewest >= std::min(before, after));
    }
}

GG_TEST("history", "keyboard navigation")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ImGuiContext& g = *ImGui::GetCurrentContext();
    auto navOn = [&](const std::string& hex) { return g.NavId == ctx->ItemInfo(rowRef(hex).c_str()).ID; };
    ctx->ItemClick("//History/**/###row_wt");
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2); // SelectOnNav presses the row the frame after the cursor lands on it
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s.head(repo));
    // The nav cursor and the selection are one thing.
    GG_CHECK(navOn(s.head(repo)));
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s.revParse(repo, "HEAD~1"));
    GG_CHECK(navOn(s.revParse(repo, "HEAD~1")));
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s.head(repo));
    GG_CHECK(navOn(s.head(repo)));
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    GG_CHECK(g.NavId == ctx->ItemInfo("//History/**/###row_wt").ID);
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
}

GG_TEST("history", "the copy-ID menu item by part clicked and Shift: all five rows")
{
    const std::string hex = "0123456789abcdef0123456789abcdef01234567";
    const auto check = [&](bool longId, bool onPrefix, bool shift, const char* label, const std::string& text) {
        const ggui::IdCopyChoice choice = ggui::idCopyChoice(hex, longId, onPrefix, shift);
        GG_CHECK_STR_EQ(choice.label, label);
        GG_CHECK_STR_EQ(choice.text, text);
    };
    check(true, true, false, "Copy 0123456", hex.substr(0, 7));
    check(true, false, false, "Copy full ID", hex);
    check(false, false, true, "Copy full ID", hex);
    check(false, true, false, "Copy 0123456", hex.substr(0, 7));
    check(false, false, false, "Copy 0123456", hex.substr(0, 7));
    // A long ID: Shift changes nothing.
    check(true, true, true, "Copy 0123456", hex.substr(0, 7));
    check(true, false, true, "Copy full ID", hex);
    // A short ID with Shift: the full ID, on the prefix too.
    check(false, true, true, "Copy full ID", hex);
    // A menu opened from the keyboard: the 7 characters, with Shift the full ID.
    GG_CHECK_STR_EQ(ggui::idCopyChoiceKeyboard(hex, false).label, "Copy 0123456");
    GG_CHECK_STR_EQ(ggui::idCopyChoiceKeyboard(hex, false).text, hex.substr(0, 7));
    GG_CHECK_STR_EQ(ggui::idCopyChoiceKeyboard(hex, true).label, "Copy full ID");
    GG_CHECK_STR_EQ(ggui::idCopyChoiceKeyboard(hex, true).text, hex);
}

GG_TEST("history", "copy ID and full description; tooltip ID")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string id = s.revParse(repo, "HEAD~2");
    // The row shows the short ID: 3 characters in the text colour, the other 4 dimmed.
    GG_CHECK(s.idShownDimmed("//History", id.substr(0, 7), 3));
    // The Copy submenu has one item that states the ID it copies: a click on the row outside the ID is the tail
    // (7 characters), Shift held at the click gives the full ID.
    ctx->ItemClick(rowRef(id).c_str(), ImGuiMouseButton_Right);
    ctx->MenuAction(ImGuiTestAction_Hover, "//$FOCUSED/Copy");
    GG_CHECK_STR_EQ(s.itemLabel("//$FOCUSED/###copy_id"), "Copy " + id.substr(0, 7) + "###copy_id");
    GG_CHECK(s.itemLabel("//$FOCUSED/###ID3").empty() && s.itemLabel("//$FOCUSED/###IDfull").empty());
    ctx->ItemClick("//$FOCUSED/###copy_id");
    GG_CHECK_STR_EQ(s.clipboard(), id.substr(0, 7));
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->Yield(2);
    ctx->ItemClick(rowRef(id).c_str(), ImGuiMouseButton_Right);
    ctx->KeyUp(ImGuiMod_Shift);
    ctx->MenuAction(ImGuiTestAction_Hover, "//$FOCUSED/Copy");
    GG_CHECK_STR_EQ(s.itemLabel("//$FOCUSED/###copy_id"), "Copy full ID###copy_id");
    ctx->ItemClick("//$FOCUSED/###copy_id");
    GG_CHECK_STR_EQ(s.clipboard(), id);
    // A right click on the ID's highlighted prefix: the 7 characters.
    const ImGuiTestItemInfo row = ctx->ItemInfo(rowRef(id).c_str());
    const ImVec2 range = s.session()->history().idPrefixRange();
    GG_REQUIRE(range.y > range.x);
    // The range spans the first 3 characters of the ID as drawn.
    GG_CHECK(std::abs((range.y - range.x) - ImGui::CalcTextSize(id.c_str(), id.c_str() + 3).x) < 0.5f);
    ctx->MouseMoveToPos(ImVec2((range.x + range.y) * 0.5f, row.RectFull.GetCenter().y));
    ctx->MouseClick(ImGuiMouseButton_Right);
    ctx->MenuAction(ImGuiTestAction_Hover, "//$FOCUSED/Copy");
    GG_CHECK_STR_EQ(s.itemLabel("//$FOCUSED/###copy_id"), "Copy " + id.substr(0, 7) + "###copy_id");
    ctx->ItemClick("//$FOCUSED/###copy_id");
    GG_CHECK_STR_EQ(s.clipboard(), id.substr(0, 7));
    // The row tooltip starts with the full ID: 7 characters in the text colour, the rest dimmed.
    ctx->MouseMove(rowRef(id).c_str());
    ctx->SleepNoSkip(kTooltipWait, 0.1f);
    GG_CHECK(s.idShownDimmed("//##Tooltip_00", id, 7));
    s.contextMenu(rowRef(id).c_str(), "Copy/Full description");
    const std::string desc = s.clipboard();
    GG_CHECK(desc.rfind(id + " Add f3", 0) == 0);
    GG_CHECK(desc.find("Author: Test User <test@example.com>") != std::string::npos);
    // Right-click selected the row.
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), id);
}

namespace {

// A history taller than the panel: 150 commits on main after the Linear fixture.
fs::path tallRepo(Scenario& s)
{
    const fs::path repo = s.fixture(Recipe::Linear);
    for (int i = 0; i < 150; ++i)
        s.git(repo, {"commit", "-q", "--allow-empty", "-m", "Main " + std::to_string(i)});
    return repo;
}

float rowTop(Scenario& s, const std::string& hex)
{
    const ImGuiTestItemInfo info = s.ctx->ItemInfo(rowRef(hex).c_str(), ImGuiTestOpFlags_NoError);
    return info.ID ? info.RectFull.Min.y : -1.0f;
}

} // namespace

GG_TEST("history", "keyboard only: nav into the list, select by arrows, Alt+Space menu, Ctrl+Space, Page/End")
{
    const fs::path repo = tallRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading() && history.rows().size() > 150; }));
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->WindowFocus("//History");
    // Down until the cursor is on the Working tree row (it starts on a header / widget above the list).
    const ImGuiID wt = ctx->ItemInfo("//History/**/###row_wt").ID;
    for (int i = 0; i < 40 && g.NavId != wt; ++i) {
        ctx->KeyPress(ImGuiKey_DownArrow);
        ctx->Yield(2);
    }
    GG_REQUIRE(g.NavId == wt);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    // Two more rows down: HEAD, then HEAD~1; the selection follows the cursor.
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    const std::string second = s.revParse(repo, "HEAD~1");
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), second);
    GG_CHECK(g.NavId == ctx->ItemInfo(rowRef(second).c_str()).ID);
    // Alt+Space opens the cursor row's context menu.
    ctx->KeyPress(ImGuiMod_Alt | ImGuiKey_Space);
    ctx->Yield(3);
    GG_CHECK(g.OpenPopupStack.Size == 1);
    ctx->KeyPress(ImGuiKey_Escape);
    ctx->Yield(3);
    GG_CHECK(g.OpenPopupStack.Size == 0);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), second);
    // Ctrl+Down moves the cursor without selecting; Ctrl+Space then adds that row.
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), second);
    GG_CHECK(history.extraSelection().empty());
    ctx->KeyPress(ImGuiMod_Ctrl | ImGuiKey_Space);
    ctx->Yield(2);
    GG_REQUIRE(history.extraSelection().size() == 1);
    GG_CHECK_STR_EQ(history.extraSelection()[0].hex(), s.revParse(repo, "HEAD~2"));
    // Plain Space on the cursor row keeps the multi-selection.
    ctx->KeyPress(ImGuiKey_Space);
    ctx->Yield(2);
    GG_CHECK_EQ(history.extraSelection().size(), static_cast<size_t>(1));
    // A plain move collapses it to one commit: from the primary one, along its branch path (HEAD~1 -> HEAD~2).
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK(history.extraSelection().empty());
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s.revParse(repo, "HEAD~2"));
    // End jumps the cursor (and the selection) to the last loaded row, past the clipper's range.
    ctx->KeyPress(ImGuiKey_End);
    ctx->Yield(5);
    GG_REQUIRE(s.session()->selection().kind == ggui::SelKind::Commit);
    const ggui::core::HistoryRow* last = nullptr;
    for (const auto& r : history.rows())
        last = &r;
    GG_REQUIRE(last != nullptr);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), last->id.hex());
    GG_CHECK(g.NavId == ctx->ItemInfo(rowRef(last->id.hex()).c_str()).ID);
}

namespace {

// Clicks a row with a modifier held (0: a plain click).
void clickRow(Scenario& s, const std::string& hex, ImGuiKeyChord mod = 0)
{
    ImGuiTestContext* ctx = s.ctx;
    if (mod)
        ctx->KeyDown(mod);
    ctx->ItemClick(rowRef(hex).c_str());
    if (mod)
        ctx->KeyUp(mod);
    ctx->Yield(2);
}

// The selected commits (the primary one and the extra ones) as a set of hex IDs.
std::set<std::string> selectedCommits(Scenario& s)
{
    std::set<std::string> out;
    if (s.session()->selection().kind == ggui::SelKind::Commit)
        out.insert(s.session()->selection().id.hex());
    for (const auto& id : s.session()->history().extraSelection())
        out.insert(id.hex());
    return out;
}

} // namespace

GG_TEST("history", "selection shape follows the selection, the extra list and a reload")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string c[5];
    for (int i = 0; i < 5; ++i)
        c[i] = s.revParse(repo, "HEAD~" + std::to_string(i));
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c[4]).c_str()); }));
    auto& history = s.session()->history();
    clickRow(s, c[1]);
    GG_CHECK(ggui::selectionShape(*s.session()).single());
    GG_CHECK(ggui::selectionShape(*s.session()).single()); // from the memo
    // Ctrl-click adds a commit: the extra list changes, the primary one stays.
    clickRow(s, c[2], ImGuiMod_Ctrl);
    GG_CHECK_EQ(ggui::selectionShape(*s.session()).count(), static_cast<size_t>(2));
    GG_CHECK(ggui::selectionShape(*s.session()).range());
    // A gap: the shape is not a range any more.
    clickRow(s, c[4], ImGuiMod_Ctrl);
    GG_CHECK_EQ(ggui::selectionShape(*s.session()).count(), static_cast<size_t>(3));
    GG_CHECK(!ggui::selectionShape(*s.session()).range());
    // A plain click on another commit.
    clickRow(s, c[0]);
    GG_CHECK(ggui::selectionShape(*s.session()).single());
    GG_CHECK_STR_EQ(ggui::selectionShape(*s.session()).ids.front().hex(), c[0]);
    // Same selection, new rows: the memo takes the new rows.
    clickRow(s, c[1], ImGuiMod_Shift);
    GG_CHECK(ggui::selectionShape(*s.session()).range());
    const size_t before = history.rows().size();
    s.git(repo, {"commit", "-q", "--allow-empty", "-m", "external"});
    GG_REQUIRE(s.waitUntil([&] { return history.rows().size() > before; }, 30.0f));
    const auto shape = ggui::selectionShape(*s.session());
    GG_CHECK(shape.range());
    GG_CHECK_EQ(shape.count(), static_cast<size_t>(2));
    GG_CHECK_EQ(history.shapeMemo.rows, history.rows().size());
    GG_CHECK_EQ(history.shapeMemo.gen, history.rowsGen());
}

GG_TEST("history", "shift-click selects the range from the anchor, downward and upward, the clicked row is primary")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string c[5];
    for (int i = 0; i < 5; ++i)
        c[i] = s.revParse(repo, "HEAD~" + std::to_string(i));
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c[4]).c_str()); }));
    auto& history = s.session()->history();
    // Downward: c1 (plain) to c3 (Shift).
    clickRow(s, c[1]);
    clickRow(s, c[3], ImGuiMod_Shift);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[3]);
    GG_CHECK_EQ(history.extraSelection().size(), static_cast<size_t>(2));
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[1], c[2], c[3]}));
    // The anchor stays: Shift-click upward replaces the range with c1 to c0.
    clickRow(s, c[0], ImGuiMod_Shift);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[0]);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[0], c[1]}));
    GG_CHECK_EQ(history.extraSelection().size(), static_cast<size_t>(1));
    // Upward from a new anchor.
    clickRow(s, c[3]);
    clickRow(s, c[1], ImGuiMod_Shift);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[1]);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[1], c[2], c[3]}));
    // Adjacent commits of a linear history are a range (the rebase item needs that).
    GG_CHECK(ggui::selectionShape(*s.session()).range());
    GG_CHECK_EQ(ggui::selectionShape(*s.session()).count(), static_cast<size_t>(3));
    // A plain click after a range clears it.
    clickRow(s, c[4]);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[4]);
    GG_CHECK(history.extraSelection().empty());
    // Shift-click on the anchor row selects just that row.
    clickRow(s, c[4], ImGuiMod_Shift);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[4]}));
}

GG_TEST("history", "shift-click after a ctrl-click takes the ctrl-clicked row as the anchor")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string c[5];
    for (int i = 0; i < 5; ++i)
        c[i] = s.revParse(repo, "HEAD~" + std::to_string(i));
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c[4]).c_str()); }));
    clickRow(s, c[0]);
    clickRow(s, c[2], ImGuiMod_Ctrl);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[0], c[2]}));
    // The range runs from c2, not from c0; it replaces the Ctrl-clicked set.
    clickRow(s, c[4], ImGuiMod_Shift);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[2], c[3], c[4]}));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[4]);
}

GG_TEST("history", "ctrl-click selects the commit when nothing or the Working tree row is selected")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string c0 = s.head(repo);
    const std::string c1 = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c1).c_str()); }));
    // Nothing selected: the Ctrl-clicked commit becomes the selection.
    s.session()->select(ggui::Selection{});
    ctx->Yield(2);
    GG_REQUIRE(s.session()->selection().kind == ggui::SelKind::None);
    clickRow(s, c0, ImGuiMod_Ctrl);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::Commit);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c0}));
    ctx->ItemClick("//History/**/###row_wt");
    ctx->Yield(2);
    GG_REQUIRE(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    clickRow(s, c1, ImGuiMod_Ctrl);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::Commit);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c1);
    GG_CHECK(s.session()->history().extraSelection().empty());
    // With a primary commit, Ctrl-click adds as before.
    clickRow(s, c0, ImGuiMod_Ctrl);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c0, c1}));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c1);
    // Shift-click with the Working tree row selected acts as a plain click.
    ctx->ItemClick("//History/**/###row_wt");
    ctx->Yield(2);
    clickRow(s, c1, ImGuiMod_Shift);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c1}));
}

GG_TEST("history", "shift+arrow extends the range from the anchor, a plain arrow collapses it")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string c[5];
    for (int i = 0; i < 5; ++i)
        c[i] = s.revParse(repo, "HEAD~" + std::to_string(i));
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c[4]).c_str()); }));
    clickRow(s, c[1]);
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_DownArrow);
    ctx->Yield(2);
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[3]);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[1], c[2], c[3]}));
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[1], c[2]}));
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[3]}));
    // A plain arrow sets the anchor; Shift+End extends the range to the last row.
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_End);
    ctx->Yield(3);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[3], c[4]}));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[4]);
}

GG_TEST("history", "shift+arrow onto the Working tree row keeps the range; a shift-click on it selects it")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string c0 = s.head(repo);
    const std::string c1 = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c1).c_str()); }));
    clickRow(s, c1);
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c0, c1}));
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::Commit);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c0, c1}));
    ctx->SetInputMode(ImGuiInputSource_Mouse);
    ctx->KeyDown(ImGuiMod_Shift);
    ctx->ItemClick("//History/**/###row_wt");
    ctx->KeyUp(ImGuiMod_Shift);
    ctx->Yield(2);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    GG_CHECK(s.session()->history().extraSelection().empty());
}

GG_TEST("history", "shift-click without a usable anchor or primary commit")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string c[5];
    for (int i = 0; i < 5; ++i)
        c[i] = s.revParse(repo, "HEAD~" + std::to_string(i));
    // Two branches: a filter on their name leaves c1 and c4 in the list.
    s.git(repo, {"branch", "pick-a", c[1]});
    s.git(repo, {"branch", "pick-b", c[4]});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c[4]).c_str()); }));
    auto& history = s.session()->history();
    // The anchor is selected but a filter hides it: the primary commit is the anchor.
    clickRow(s, c[1]);
    clickRow(s, c[3], ImGuiMod_Ctrl);
    ctx->ItemInputValue("//History/##hist_filter", "pick-");
    GG_REQUIRE(s.waitUntil([&] { return history.visibleIds().size() == 2; }));
    ctx->Yield(2);
    clickRow(s, c[4], ImGuiMod_Shift);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[1], c[4]}));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), c[4]);
    ctx->ItemInputValue("//History/##hist_filter", "");
    GG_REQUIRE(s.waitUntil([&] { return history.visibleIds().size() == history.rows().size(); }));
    ctx->Yield(2);
    // A Ctrl-click that removes the anchor row: the anchor is the primary commit.
    clickRow(s, c[0]);
    clickRow(s, c[2], ImGuiMod_Ctrl);
    clickRow(s, c[2], ImGuiMod_Ctrl);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[0]}));
    clickRow(s, c[3], ImGuiMod_Shift);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[0], c[1], c[2], c[3]}));
    // The selection is not a commit any more (a stash from a side panel): Shift-click is a plain click.
    clickRow(s, c[0]);
    clickRow(s, c[2], ImGuiMod_Ctrl);
    s.session()->select(ggui::Selection{});
    ctx->Yield(2);
    clickRow(s, c[4], ImGuiMod_Shift);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{c[4]}));
}

GG_TEST("history", "keyboard: a programmatic selection moves the nav cursor, so the next arrow is relative to it")
{
    const fs::path repo = tallRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading() && history.rows().size() > 150; }));
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    ctx->WindowFocus("//History");
    const ImGuiID wt = ctx->ItemInfo("//History/**/###row_wt").ID;
    for (int i = 0; i < 40 && g.NavId != wt; ++i) {
        ctx->KeyPress(ImGuiKey_DownArrow);
        ctx->Yield(2);
    }
    GG_REQUIRE(g.NavId == wt);
    // Reveal a commit far below (what Branches / a pending reveal / F7 do): selection and cursor go there.
    const std::string far = s.revParse(repo, "HEAD~100");
    s.session()->revealCommit(ggui::core::Oid::fromHex(far));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->selection().id.hex() == far && s.itemExists(rowRef(far).c_str()); }));
    ctx->Yield(3);
    GG_CHECK(g.NavId == ctx->ItemInfo(rowRef(far).c_str()).ID);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(3);
    const std::string next = s.revParse(repo, "HEAD~101");
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), next);
    GG_CHECK(g.NavId == ctx->ItemInfo(rowRef(next).c_str()).ID);
}

GG_TEST("history", "scroll position stays anchored on the rows in view")
{
    const fs::path repo = tallRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading() && history.rows().size() > 150; }));
    // Walk down to a row in the middle with the keyboard (the list scrolls along).
    const std::string viewed = s.revParse(repo, "HEAD~75");
    ctx->ItemClick(rowRef(s.head(repo)).c_str());
    for (int i = 0; i < 75; ++i)
        ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(3);
    GG_REQUIRE(s.session()->selection().id.hex() == viewed);
    const float before = rowTop(s, viewed);
    GG_REQUIRE(before > 0.0f);
    // New commits made with plain git arrive at the top (a refresh reloads History).
    for (int i = 0; i < 5; ++i)
        s.git(repo, {"commit", "-q", "--allow-empty", "-m", "Newer " + std::to_string(i)});
    GG_REQUIRE(s.waitUntil([&] { return history.row(ggui::core::Oid::fromHex(s.head(repo))) != nullptr && !history.loading(); }));
    ctx->Yield(5);
    GG_CHECK(std::abs(rowTop(s, viewed) - before) < 1.0f);
    // The Index row appears above the commits.
    s.write(repo, "staged.txt", "x\n");
    s.git(repo, {"add", "staged.txt"});
    GG_REQUIRE(s.waitUntil([&] { return s.session()->status() && !s.session()->status()->staged.empty(); }));
    ctx->Yield(5);
    GG_CHECK(std::abs(rowTop(s, viewed) - before) < 1.0f);
    // Scrolling to the selection still wins (keyboard navigation).
    for (int i = 0; i < 40; ++i)
        ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(3);
    const std::string below = s.revParse(repo, "HEAD~" + std::to_string(75 + 5 + 40));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), below);
    GG_CHECK(rowTop(s, below) > 0.0f);
}

GG_TEST("history", "tooltips wait until scrolling stops")
{
    const fs::path repo = tallRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading() && history.rows().size() > 150; }));
    const std::string row = s.revParse(repo, "HEAD~10");
    auto tipShown = [&] {
        ImGuiWindow* tip = ctx->GetWindowByRef("//##Tooltip_00");
        return tip != nullptr && tip->Active;
    };
    ctx->MouseMove(rowRef(row).c_str());
    GG_CHECK(s.waitUntil([&] { return tipShown(); }, 5.0f));
    // While the wheel scrolls the list, no tooltip (whatever row is under the mouse). The wheel turns in every
    // frame, so the scroll position changes in every frame: a slow frame cannot let the quiet time pass.
    for (int i = 0; i < 6; ++i) {
        ctx->MouseWheelY(i % 2 == 0 ? -1.0f : 1.0f);
        ctx->Yield(1);
        GG_CHECK(history.scrolling());
        GG_CHECK(!tipShown());
    }
    // Once it stops, tooltips come back.
    GG_CHECK(s.waitUntil([&] { return tipShown(); }, 5.0f));
    GG_CHECK(!history.scrolling());
}

GG_TEST("history", "tooltip text is built once while the tooltip stays shown")
{
    const fs::path repo = tallRepo(s);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading() && history.rows().size() > 20; }));
    // Two adjacent rows: the mouse does not pass over another row on its way from one to the other.
    const std::string first = s.revParse(repo, "HEAD~3");
    const std::string second = s.revParse(repo, "HEAD~4");
    auto tipShown = [&] {
        ImGuiWindow* tip = ctx->GetWindowByRef("//##Tooltip_00");
        return tip != nullptr && tip->Active;
    };
    const int start = ggui::tooltipTextBuilds();
    ctx->MouseMove(rowRef(first).c_str());
    ctx->SleepNoSkip(kTooltipWait, 0.1f);
    GG_CHECK(tipShown());
    GG_CHECK(ggui::tooltipTextBuilds() > start);
    // Shown for many more frames: its text was built when it appeared, and not again.
    const int built = ggui::tooltipTextBuilds();
    ctx->Yield(10);
    GG_CHECK(tipShown());
    GG_CHECK_EQ(ggui::tooltipTextBuilds(), built);
    // The next row's tooltip is another text: built once more, then kept.
    ctx->MouseMove(rowRef(second).c_str());
    ctx->SleepNoSkip(kTooltipWait, 0.1f);
    GG_CHECK(tipShown());
    GG_CHECK_EQ(ggui::tooltipTextBuilds(), built + 1);
    ctx->Yield(10);
    GG_CHECK(tipShown());
    GG_CHECK_EQ(ggui::tooltipTextBuilds(), built + 1);
}

GG_TEST("history", "large history: first page, Show more, reveal, cancel")
{
    const fs::path repo = s.largeFixture();
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 60.0f));
    GG_CHECK(history.truncated());
    GG_CHECK_EQ(history.rows().size(), static_cast<size_t>(ggui::HistoryPanel::kPageSize));
    // The walk stopped after a page; the last row loads the next one.
    ctx->ScrollToBottom(s.child("//History", "##hist_table").c_str());
    ctx->ItemClick("//History/**/###hist_load_more");
    GG_CHECK(s.waitUntil([&] { return history.rows().size() >= 2u * ggui::HistoryPanel::kPageSize; }, 60.0f));

    // Reveal a commit far beyond what is loaded: tag t/0 points near the root.
    const std::string deep = s.revParse(repo, "t/0^{commit}");
    GG_REQUIRE(history.row(Oid::fromHex(deep)) == nullptr);
    s.showPanel("Tags");
    ctx->ItemInputValue("//Tags/##tag_filter", "t/0");
    ctx->Yield(2);
    s.contextMenu("//Tags/tag_t:0/###tag_t:0", "Reveal");
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == deep; }, 120.0f));
    GG_CHECK(history.row(Oid::fromHex(deep)) != nullptr);
}

namespace {

// Loads `pages` pages of the large fixture, selects row `at` and scrolls row `view` into view. Sets the scroll.
void loadAndSelect(Scenario& s, int pages, size_t at, size_t view, float& scrollOut)
{
    auto* ctx = s.ctx;
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 60.0f));
    while (history.rows().size() < static_cast<size_t>(pages) * ggui::HistoryPanel::kPageSize) {
        history.showMore();
        ctx->Yield(2);
        GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 120.0f));
    }
    s.session()->selectCommit(history.rows()[at].id);
    ctx->Yield(2);
    const auto table = s.child("//History", "##hist_table");
    ImGuiWindow* w = ctx->GetWindowByRef(table.c_str());
    const float pitch = w->ContentSize.y / static_cast<float>(history.rows().size() + 4);
    ctx->ScrollTo(table.c_str(), ImGuiAxis_Y, static_cast<float>(view) * pitch - 100.0f);
    ctx->Yield(3);
    GG_REQUIRE(s.itemExists(rowRef(history.rows()[view].id.hex()).c_str()));
    scrollOut = w->Scroll.y;
}

float tableScroll(Scenario& s)
{
    ImGuiWindow* w = s.ctx->GetWindowByRef(s.child("//History", "##hist_table").c_str());
    return w ? w->Scroll.y : -1.0f;
}

// Reloads and waits for the first swap of the rows.
void reloadToSwap(Scenario& s)
{
    auto& history = s.session()->history();
    const size_t gen = history.rowsGen();
    history.reload();
    GG_CHECK(s.waitUntil([&] {
        if (history.rowsGen() == gen)
            return false;
        return true;
    }, 120.0f));
}

} // namespace

GG_TEST("history", "a reload of a long history swaps before the walk ends and keeps selection and scroll")
{
    GG_REQUIRE(s.openRepository(s.largeFixture()));
    auto& history = s.session()->history();
    float scroll = 0;
    loadAndSelect(s, 3, 100, 100, scroll);
    const size_t before = history.rows().size();
    const Oid sel = s.session()->selection().id;
    reloadToSwap(s);
    GG_CHECK(history.lastStageTarget() < before);
    GG_CHECK(history.lastStageTarget() >= static_cast<size_t>(ggui::HistoryPanel::kPageSize));
    GG_CHECK(s.session()->selection().id == sel);
    ctx->Yield(3);
    GG_CHECK(std::abs(tableScroll(s) - scroll) < 1.0f);
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 120.0f));
    GG_CHECK_EQ(history.rows().size(), before);
}

GG_TEST("history", "a selection far below the shown rows survives a reload")
{
    GG_REQUIRE(s.openRepository(s.largeFixture()));
    auto& history = s.session()->history();
    const size_t at = 2u * ggui::HistoryPanel::kPageSize;
    float scroll = 0;
    loadAndSelect(s, 3, at, 0, scroll); // the view is at the top, the selection is far below it
    const Oid sel = history.rows()[at].id;
    const size_t before = history.rows().size();
    reloadToSwap(s);
    GG_CHECK(history.lastStageTarget() >= at + 1);
    GG_CHECK(history.lastStageTarget() < before);
    GG_CHECK(s.session()->selection().id == sel);
    GG_CHECK(history.row(sel) != nullptr);
    ctx->Yield(3);
    GG_CHECK(std::abs(tableScroll(s) - scroll) < 1.0f);
}

GG_TEST("history", "the rows shown at a reload stay in the partial list")
{
    GG_REQUIRE(s.openRepository(s.largeFixture()));
    auto& history = s.session()->history();
    const size_t view = 3500;
    float scroll = 0;
    loadAndSelect(s, 4, 100, view, scroll); // the selection is near the top, the view is far below it
    const size_t before = history.rows().size();
    reloadToSwap(s);
    GG_CHECK(history.lastStageTarget() >= std::min(before, view + ggui::HistoryPanel::kPageSize));
    GG_CHECK(history.lastStageTarget() < before);
    ctx->Yield(3);
    GG_CHECK(std::abs(tableScroll(s) - scroll) < 1.0f);
}

GG_TEST("history", "cancel a long history load and a reveal")
{
    const fs::path repo = s.largeFixture();
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 60.0f));
    // Reveal a deep commit: the walk loads more than a page. Cancel it from the toolbar mid-walk.
    const std::string root = s.revParse(repo, "t/0^{commit}");
    s.showPanel("Tags");
    ctx->ItemInputValue("//Tags/##tag_filter", "t/0");
    ctx->Yield(2);
    s.contextMenu("//Tags/tag_t:0/###tag_t:0", "Reveal");
    GG_CHECK(s.waitUntil([&] { return history.rows().size() > static_cast<size_t>(ggui::HistoryPanel::kPageSize) + 100; }, static_cast<float>(timeBudgetMs(60000) / 1000)));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//###Toolbar/Cancel##tb_cancel"); }, 10.0f));
    ctx->ItemClick("//###Toolbar/Cancel##tb_cancel");
    // Other reads (the working tree status of the large fixture) finish on their own; on a slow
    // runner that alone can take 30 s.
    // idle() also needs an empty event queue: the cancelled walk sends its last batch as it stops.
    GG_CHECK(s.waitUntil([&] { return s.session()->activities().empty() && s.session()->idle() && !history.loading(); }, static_cast<float>(timeBudgetMs(60000) / 1000)));
    // The walk stopped: part of the history is loaded, the target is not, and nothing is selected.
    const size_t loaded = history.rows().size();
    GG_CHECK(loaded > static_cast<size_t>(ggui::HistoryPanel::kPageSize));
    GG_CHECK(history.row(Oid::fromHex(root)) == nullptr);
    GG_CHECK(s.session()->selection().id.hex() != root);
    // No walk runs on after the cancel.
    ctx->SleepNoSkip(1.0f, 0.1f);
    GG_CHECK_EQ(history.rows().size(), loaded);
}

GG_TEST("history", "Show more after a cancelled reveal leaves no gap in the rows")
{
    const fs::path repo = s.largeFixture();
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 60.0f));
    s.showPanel("Tags");
    ctx->ItemInputValue("//Tags/##tag_filter", "t/0");
    ctx->Yield(2);
    s.contextMenu("//Tags/tag_t:0/###tag_t:0", "Reveal");
    // Let the walk emit a few batches, then cancel it in the middle of a batch.
    GG_CHECK(s.waitUntil([&] { return history.rows().size() > static_cast<size_t>(ggui::HistoryPanel::kPageSize) + 100; }, 60.0f));
    s.session()->cancelAll();
    GG_CHECK(s.waitUntil([&] { return s.session()->activities().empty(); }, static_cast<float>(timeBudgetMs(60000) / 1000)));
    history.showMore();
    GG_CHECK(s.waitUntil([&] { return !history.loading(); }, 60.0f));
    // Every loaded commit has a loaded child or a ref: a row lost in a gap leaves its parent without both.
    std::set<Oid> parents;
    for (const auto& r : history.rows())
        parents.insert(r.parents.begin(), r.parents.end());
    int orphans = 0;
    for (const auto& r : history.rows())
        if (r.refs.empty() && parents.count(r.id) == 0)
            ++orphans;
    GG_CHECK_EQ(orphans, 0);
}

GG_TEST("history", "elideMiddle cuts on codepoint boundaries and leaves short names alone")
{
    using ggui::elideMiddle;
    const std::string dots = "\xE2\x80\xA6";
    // Exactly prefix + suffix + 1 characters stay; one more is elided.
    GG_CHECK_STR_EQ(elideMiddle("abcdefgh", 4, 3), "abcdefgh");
    GG_CHECK_STR_EQ(elideMiddle("abcdefghi", 4, 3), "abcd" + dots + "ghi");
    // Multi-byte names count and cut in codepoints.
    const std::string lt = "\xC4\x85\xC4\x8D\xC4\x99\xC4\x97\xC4\xAF\xC5\xA1\xC5\xB3\xC5\xAB\xC5\xBE"; // ąčęėįšųūž
    const std::string name = lt + "-" + lt + "-" + lt;
    const std::string got = elideMiddle(name, 3, 2);
    GG_CHECK_STR_EQ(got, "\xC4\x85\xC4\x8D\xC4\x99" + dots + "\xC5\xAB\xC5\xBE");
    GG_CHECK_STR_EQ(elideMiddle(lt + "-", 8, 1), lt + "-"); // 10 characters, limit 10
    GG_CHECK_STR_EQ(elideMiddle(lt + "-", 7, 1), lt.substr(0, 14) + dots + "-");
    // Lengths below 1 act as 1.
    GG_CHECK_STR_EQ(elideMiddle("abcd", 0, 0), "a" + dots + "d");
    GG_CHECK_STR_EQ(elideMiddle("abc", -5, 0), "abc");
    GG_CHECK_STR_EQ(elideMiddle("", 1, 1), "");
}

GG_TEST("history", "a long branch or tag name is elided in its badge, the ID keeps the full name, and the settings set the lengths")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string longName = "a-very-long-branch-name-for-elision";
    const std::string longTag = "a-very-long-tag-name-for-the-elision";
    s.git(repo, {"branch", longName, "main"});
    s.git(repo, {"tag", longTag, "main"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "main");
    const std::string dots = "\xE2\x80\xA6";
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, tip) != nullptr && !s.session()->history().loading(); }));
    ctx->Yield(2);
    const std::string longRef = "//History/**/" + tip + "/###badge_" + longName;
    const std::string shortRef = "//History/**/" + tip + "/###badge_main";
    GG_REQUIRE(s.itemExists(longRef.c_str()));
    GG_REQUIRE(s.itemExists(shortRef.c_str()));
    // The label is the icon, a space, the visible text and the ID part (the test engine keeps its first 31 bytes).
    auto visible = [&](const std::string& ref) {
        const std::string label = s.itemLabel(ref.c_str());
        return label.substr(0, label.find("###"));
    };
    auto endsWith = [](const std::string& a, const std::string& b) { return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0; };
    GG_CHECK(endsWith(visible(longRef), " " + longName.substr(0, 12) + dots + longName.substr(longName.size() - 12)));
    GG_CHECK(endsWith(visible(shortRef), " main"));
    // A tag's badge follows the same rule.
    const std::string tagRef = "//History/**/" + tip + "/###badge_" + longTag;
    GG_REQUIRE(s.itemExists(tagRef.c_str()));
    GG_CHECK(endsWith(visible(tagRef), " " + longTag.substr(0, 12) + dots + longTag.substr(longTag.size() - 12)));
    // The Settings fields change the lengths.
    s.app.openSettings();
    ctx->Yield(2);
    ctx->ItemInputValue("//Settings/##settings_tabs/General/History badge prefix##badge_prefix", 4);
    ctx->ItemInputValue("//Settings/##settings_tabs/General/History badge suffix##badge_suffix", 3);
    ctx->Yield(3);
    GG_CHECK_EQ(s.app.settings().data().historyBadgePrefix, 4);
    GG_CHECK_EQ(s.app.settings().data().historyBadgeSuffix, 3);
    GG_CHECK(endsWith(visible(longRef), " " + longName.substr(0, 4) + dots + longName.substr(longName.size() - 3)));
    GG_CHECK(endsWith(visible(tagRef), " " + longTag.substr(0, 4) + dots + longTag.substr(longTag.size() - 3)));
    GG_CHECK(endsWith(visible(shortRef), " main")); // 4 characters: 4 + 3 + 1 would still hold it
    // Out-of-range values are clamped.
    ctx->ItemInputValue("//Settings/##settings_tabs/General/History badge prefix##badge_prefix", 0);
    ctx->ItemInputValue("//Settings/##settings_tabs/General/History badge suffix##badge_suffix", 500);
    ctx->Yield(3);
    GG_CHECK_EQ(s.app.settings().data().historyBadgePrefix, 1);
    GG_CHECK_EQ(s.app.settings().data().historyBadgeSuffix, 100);
    ctx->ItemInputValue("//Settings/##settings_tabs/General/History badge prefix##badge_prefix", 4);
    ctx->ItemInputValue("//Settings/##settings_tabs/General/History badge suffix##badge_suffix", 3);
    ctx->Yield(3);
    // They are read back by a restart (settings.json).
    GG_REQUIRE(s.waitIdle());
    s.app.resetForTest();
    ctx->Yield(2);
    GG_CHECK_EQ(s.app.settings().data().historyBadgePrefix, 4);
    GG_CHECK_EQ(s.app.settings().data().historyBadgeSuffix, 3);
}

GG_TEST("history", "the row tooltip lists every shown ref as a badge with its whole name, wrapped onto several lines")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string longName = "a-very-long-branch-name-for-elision";
    const std::string longTag = "a-very-long-tag-name-for-the-elision";
    s.git(repo, {"branch", longName, "main"});
    s.git(repo, {"tag", longTag, "main"});
    s.git(repo, {"branch", "hiddenone", "main"});
    for (int i = 0; i < 8; ++i)
        s.git(repo, {"branch", "another-long-branch-name-number-" + std::to_string(i), "main"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "main");
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, tip) != nullptr && !s.session()->history().loading(); }));
    ctx->Yield(2);
    // The branch "hiddenone" is hidden: the row and the tooltip leave its badge out.
    s.toggleVisibility("//Branches/branch_hiddenone/###branch_hiddenone");
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->history().loading() && findRow(s, tip) != nullptr; }));
    ctx->Yield(2);
    ctx->MouseMove(rowRef(tip).c_str());
    ctx->SleepNoSkip(kTooltipWait, 0.1f);
    const std::string tipRef = "//##Tooltip_00/###badge_";
    GG_REQUIRE(s.itemExists((tipRef + "main").c_str()));
    GG_CHECK(!s.itemExists((tipRef + "hiddenone").c_str()));
    // The tooltip shows the whole name where the row elides it.
    const ImGuiTestItemInfo row = ctx->ItemInfo(("//History/**/" + tip + "/###badge_" + longName).c_str());
    const ImGuiTestItemInfo whole = ctx->ItemInfo((tipRef + longName).c_str());
    const ImGuiTestItemInfo wholeTag = ctx->ItemInfo((tipRef + longTag).c_str());
    GG_REQUIRE(whole.ID != 0 && wholeTag.ID != 0 && row.ID != 0);
    GG_CHECK(whole.RectFull.GetWidth() > row.RectFull.GetWidth());
    GG_CHECK(whole.RectFull.GetWidth() > ImGui::CalcTextSize(longName.c_str()).x);
    GG_CHECK(wholeTag.RectFull.GetWidth() > ImGui::CalcTextSize(longTag.c_str()).x);
    // Many badges wrap: they sit on more than one line, and none is wider than the tooltip's wrap width.
    float minY = whole.RectFull.Min.y, maxY = whole.RectFull.Min.y;
    for (int i = 0; i < 8; ++i) {
        const ImGuiTestItemInfo info = ctx->ItemInfo((tipRef + "another-long-branch-name-number-" + std::to_string(i)).c_str());
        GG_REQUIRE(info.ID != 0);
        minY = std::min(minY, info.RectFull.Min.y);
        maxY = std::max(maxY, info.RectFull.Min.y);
    }
    GG_CHECK(maxY - minY > ImGui::GetTextLineHeight());
    // The pill rows do not touch: the gap between the bottom of a row and the top of the next is at least 4 px.
    std::vector<ImGuiTestItemInfo> pills;
    for (int i = 0; i < 8; ++i)
        pills.push_back(ctx->ItemInfo((tipRef + "another-long-branch-name-number-" + std::to_string(i)).c_str()));
    float minGap = 1e9f;
    for (const auto& a : pills)
        for (const auto& b : pills)
            if (b.RectFull.Min.y > a.RectFull.Max.y - 1.0f)
                minGap = std::min(minGap, b.RectFull.Min.y - a.RectFull.Max.y);
    GG_CHECK(minGap < 1e8f);
    GG_CHECK(minGap >= 4.0f);
}

GG_TEST("history", "first rows of a large history appear quickly")
{
    // GGUI_PERF_REPO measures another repository as well (a real one, opened read-only).
    std::vector<fs::path> repos{s.largeFixture()};
    if (const char* extra = std::getenv("GGUI_PERF_REPO"))
        repos.emplace_back(extra);
    // Load only adds time to the wall latency. A regression raises every sample, so the best of
    // three opens still fails it.
    constexpr int opens = 3;
    // Load slows the tools too. A reference command on the same repo, timed just before each
    // open, shows the machine speed. The limit grows with the best reference. A regression of
    // the open does not slow the reference, so it still fails.
    constexpr double refFactor = 13.0; // idle ratio open/reference is 7.8 to 9.2: idle keeps the 700 ms floor
    for (const fs::path& repo : repos) {
        long long best = std::numeric_limits<long long>::max();
        double bestRefMs = 1e9;
        for (int attempt = 0; attempt < opens; ++attempt) {
            const auto refStart = std::chrono::steady_clock::now();
            s.gitOut(repo, {"rev-list", "--count", "HEAD"});
            bestRefMs = std::min(bestRefMs,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - refStart).count());
            // Timed from the Open click on Welcome, not from when the harness sees an idle session.
            ctx->ItemInputValue("//Welcome/##welcome_path", repo.string().c_str());
            const auto start = std::chrono::steady_clock::now();
            ctx->ItemClick("//Welcome/Open");
            GG_REQUIRE(s.waitUntil([&] { return s.session() && s.session()->history().rows().size() >= 50; }, 60.0f));
            auto& history = s.session()->history();
            const auto first = std::chrono::steady_clock::now();
            GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 120.0f));
            const auto done = std::chrono::steady_clock::now();
            const auto ms = [&](auto t) { return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t - start).count()); };
            ctx->LogInfo("%s: first rows %lld ms, page complete %lld ms, %zu rows", repo.string().c_str(), ms(first), ms(done),
                history.rows().size());
            spdlog::info("history timing {}: first rows {} ms, page {} ms, {} rows", repo.string(), ms(first), ms(done),
                history.rows().size());
            best = std::min(best, ms(first));
            ctx->MenuClick("//##MainMenuBar/Repository/Close repository");
            ctx->Yield(3);
        }
        const double limitMs = std::max(timeBudgetMs(700), refFactor * bestRefMs);
        ctx->LogInfo("%s: best first rows %lld ms, best reference %.0f ms, ratio %.2f, limit %.0f ms",
            repo.string().c_str(), best, bestRefMs, best / bestRefMs, limitMs);
        spdlog::info("history timing {}: best first rows {} ms, best reference {:.0f} ms, ratio {:.2f}, limit {:.0f} ms",
            repo.string(), best, bestRefMs, best / bestRefMs, limitMs);
        GG_CHECK(static_cast<double>(best) <= limitMs);
    }
}

namespace {

// A badge by its row and name. The ID is computed (a '/' in a name does not go through a wildcard reference).
ImGuiTestItemInfo badgeItem(Scenario& s, const std::string& hex, const std::string& name)
{
    const ImGuiTestItemInfo row = s.ctx->ItemInfo(rowRef(hex).c_str(), ImGuiTestOpFlags_NoError);
    if (row.ID == 0)
        return {};
    return s.ctx->ItemInfo(ImGuiTestRef(ImHashStr(("###badge_" + name).c_str(), 0, row.ParentID)), ImGuiTestOpFlags_NoError);
}

bool badgeShown(Scenario& s, const std::string& hex, const std::string& name) { return badgeItem(s, hex, name).ID != 0; }

// A badge takes no hover: the mouse goes to its centre and the row below it gets the click.
void clickBadge(Scenario& s, const std::string& hex, const std::string& name, ImGuiMouseButton button)
{
    s.ctx->MouseMoveToPos(badgeItem(s, hex, name).RectFull.GetCenter());
    s.ctx->MouseClick(button);
}

// A double click on a badge (the double click on a row is ctx->ItemDoubleClick).
void doubleClickBadge(Scenario& s, const std::string& hex, const std::string& name)
{
    s.ctx->MouseMoveToPos(badgeItem(s, hex, name).RectFull.GetCenter());
    s.ctx->MouseDoubleClick(ImGuiMouseButton_Left);
}

// Lets the double click time pass, so that the next click is not a part of the last one.
void waitOutDoubleClick(Scenario& s) { s.ctx->SleepNoSkip(2.0f * ImGui::GetIO().MouseDoubleClickTime, 0.1f); }

bool onBranch(Scenario& s, const std::string& name)
{
    const auto snap = s.session()->snapshot();
    return !snap->headDetached && snap->headBranch == name;
}

bool detachedAt(Scenario& s, const std::string& hex)
{
    const auto snap = s.session()->snapshot();
    return snap->headDetached && snap->head.hex() == hex;
}

} // namespace

GG_TEST("history", "a right click on a local branch badge shows the branch menu and selects the row")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "side");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "side"); }));
    GG_CHECK(s.session()->selection().id.hex() != tip);
    clickBadge(s, tip, "side", ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Rename..."); }));
    // The items of the branch menu, not the commit menu.
    GG_CHECK(s.itemExists("//$FOCUSED/Merge into HEAD..."));
    GG_CHECK(s.itemExists("//$FOCUSED/Create branch..."));
    GG_CHECK(!s.itemExists("//$FOCUSED/Create tag..."));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), tip);
    ctx->KeyPress(ImGuiKey_Escape);
    // A left click on the badge selects its row.
    ctx->ItemClick(rowRef(s.revParse(repo, "HEAD")).c_str());
    GG_CHECK(s.session()->selection().id.hex() != tip);
    clickBadge(s, tip, "side", ImGuiMouseButton_Left);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), tip);
}

GG_TEST("history", "the branch badge menu hides the branch")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "side");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "side"); }));
    clickBadge(s, tip, "side", ImGuiMouseButton_Right);
    ctx->MenuClick("//$FOCUSED/###history_visibility");
    GG_CHECK(s.waitUntil([&] { return !badgeShown(s, tip, "side"); }));
    GG_CHECK(!s.session()->history().refStoredVisible("refs/heads/side"));
}

GG_TEST("history", "an item of the branch menu works from the badge")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "side");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "side"); }));
    clickBadge(s, tip, "side", ImGuiMouseButton_Right);
    ctx->MenuClick("//$FOCUSED/Rename...");
    GG_REQUIRE(s.dialogOpen("Rename branch"));
    s.dialogText("Rename branch", "name", "renamed");
    s.dialogButton("Rename branch", "Rename");
    GG_CHECK(s.waitUntil([&] { return s.session()->snapshot()->findBranch("renamed") != nullptr; }));
    GG_CHECK(s.session()->snapshot()->findBranch("side") == nullptr);
    GG_CHECK_STR_EQ(s.revParse(repo, "renamed"), tip);
}

GG_TEST("history", "a right click on a remote branch badge and on a tag badge shows their menus")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"tag", "v1.0", "HEAD~1"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string remoteTip = s.revParse(repo, "origin/main");
    const std::string tagTip = s.revParse(repo, "v1.0");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tagTip, "v1.0"); }));
    GG_CHECK(hasBadge(findRow(s, remoteTip), ggui::core::RefKind::RemoteBranch, "origin/main"));
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, remoteTip, "origin/main"); }));
    clickBadge(s, remoteTip, "origin/main", ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Delete remote..."); }));
    GG_CHECK(s.itemExists("//$FOCUSED/Create local branch..."));
    GG_CHECK(s.itemExists("//$FOCUSED/Create branch..."));
    GG_CHECK(!s.itemExists("//$FOCUSED/Create tag..."));
    ctx->KeyPress(ImGuiKey_Escape);
    clickBadge(s, tagTip, "v1.0", ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Push tag"); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Create branch..."));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), tagTip);
    ctx->KeyPress(ImGuiKey_Escape);
    // The Copy name item of the tag menu.
    clickBadge(s, tagTip, "v1.0", ImGuiMouseButton_Right);
    ctx->MenuClick("//$FOCUSED/Copy name");
    GG_CHECK_STR_EQ(s.clipboard(), "v1.0");
}

GG_TEST("history", "a right click on the row outside its badges shows the commit menu")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "side");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "side"); }));
    const ImGuiTestItemInfo row = ctx->ItemInfo(rowRef(tip).c_str());
    ctx->MouseMoveToPos(ImVec2(row.RectFull.Max.x - 4.0f, row.RectFull.GetCenter().y));
    ctx->MouseClick(ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Create branch..."); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Rename..."));
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("history", "a right click on the Author cell of a row with more badges than fit shows the commit menu")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    // Twelve badges of 25 characters each are wider than the Description column: the ones that do not fit are
    // clipped and lie under the Author and Date cells.
    for (int i = 0; i < 12; ++i)
        s.git(repo, {"branch", "a-very-long-branch-name-for-clipping-" + std::to_string(i), "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "HEAD~2");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "a-very-long-branch-name-for-clipping-11"); }));
    const ImGuiTestItemInfo row = ctx->ItemInfo(rowRef(tip).c_str());
    // Where the Author cell is: the Date column is 8 and the Author column 9 font sizes wide.
    const float fontSize = ImGui::GetFontSize();
    const float x = row.RectFull.Max.x - fontSize * 8 - fontSize * 4.5f;
    // The clicked place is under a badge that is not visible.
    bool covered = false;
    for (int i = 0; i < 12; ++i) {
        const ImRect r = badgeItem(s, tip, "a-very-long-branch-name-for-clipping-" + std::to_string(i)).RectFull;
        covered = covered || (r.Min.x <= x && x <= r.Max.x);
    }
    GG_CHECK(covered);
    ctx->MouseMoveToPos(ImVec2(x, row.RectFull.GetCenter().y));
    ctx->MouseClick(ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Create branch..."); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Rename..."));
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("history", "the badge menu closes when its ref goes away")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "side"); }));
    clickBadge(s, tip, "side", ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Rename..."); }));
    // The branch is renamed outside ggui: its badge and the menu go.
    s.git(repo, {"branch", "-m", "side", "gone"});
    GG_REQUIRE(s.waitUntil([&] { return s.session()->snapshot()->findBranch("gone") != nullptr; }));
    GG_CHECK(s.waitUntil([&] { return !s.itemExists("//$FOCUSED/Rename..."); }));
    GG_CHECK(s.itemExists(rowRef(tip).c_str()));
}

GG_TEST("history", "a right click on a worktree badge shows the worktree menu")
{
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    GG_REQUIRE(s.openRepository(repo));
    const auto snap = s.session()->snapshot();
    const ggui::core::WorktreeInfo* linked = nullptr;
    for (const auto& w : snap->worktrees)
        if (!w.isCurrent && !w.bare && !w.head.isNull() && !linked)
            linked = &w;
    GG_REQUIRE(linked != nullptr);
    const std::string head = linked->head.hex();
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, head, linked->name); }));
    clickBadge(s, head, linked->name, ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Open in new window"); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Create branch..."));
    ctx->MenuClick("//$FOCUSED/Copy name");
    GG_CHECK_STR_EQ(s.clipboard(), linked->name);
}

GG_TEST("history", "a right click on a stash badge shows the stash menu")
{
    const fs::path repo = s.fixture(Recipe::Stashes);
    GG_REQUIRE(s.openRepository(repo));
    const std::string base = s.revParse(repo, "stash@{0}^1");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, base, "stash@{0}"); }));
    clickBadge(s, base, "stash@{0}", ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Branch from stash..."); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Create branch..."));
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("history", "a double click on a row with one branch checks it out")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "side");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(tip).c_str()); }));
    ctx->ItemDoubleClick(rowRef(tip).c_str());
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "side"); }));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), tip);
}

GG_TEST("history", "a double click on a row with two branches asks which")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "one", "HEAD~2"});
    s.git(repo, {"branch", "two", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "one");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(tip).c_str()); }));
    ctx->ItemDoubleClick(rowRef(tip).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Detached"); }));
    GG_CHECK(onBranch(s, "main"));
    ctx->MenuClick("//$FOCUSED/two");
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "two"); }));
}

GG_TEST("history", "the Detached item of the branch choice asks, then detaches")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "one", "HEAD~2"});
    s.git(repo, {"branch", "two", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "one");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(tip).c_str()); }));
    ctx->ItemDoubleClick(rowRef(tip).c_str());
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Detached"); }));
    ctx->MenuClick("//$FOCUSED/Detached");
    GG_REQUIRE(s.dialogOpen("Checkout detached"));
    GG_CHECK(onBranch(s, "main"));
    s.dialogButton("Checkout detached", "Checkout");
    GG_CHECK(s.waitUntil([&] { return detachedAt(s, tip); }));
}

GG_TEST("history", "a double click on a row without a branch asks, then detaches")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string commit = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(commit).c_str()); }));
    ctx->ItemDoubleClick(rowRef(commit).c_str());
    GG_REQUIRE(s.dialogOpen("Checkout detached"));
    s.dialogButton("Checkout detached", "Cancel");
    GG_CHECK(s.waitIdle());
    GG_CHECK(onBranch(s, "main"));
    waitOutDoubleClick(s);
    ctx->ItemDoubleClick(rowRef(commit).c_str());
    GG_REQUIRE(s.dialogOpen("Checkout detached"));
    s.dialogButton("Checkout detached", "Checkout");
    GG_CHECK(s.waitUntil([&] { return detachedAt(s, commit); }));
}

GG_TEST("history", "a double click on the row of the current branch does nothing")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    // A second branch on the commit: without the guard the chooser would open.
    s.git(repo, {"branch", "other", "HEAD"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(tip).c_str()); }));
    ctx->ItemDoubleClick(rowRef(tip).c_str());
    GG_CHECK(s.waitIdle());
    ctx->Yield(3);
    GG_CHECK(!s.dialogOpen("Checkout detached", 1.0f));
    GG_CHECK(!s.itemExists("//$FOCUSED/Detached"));
    GG_CHECK(onBranch(s, "main"));
}

GG_TEST("history", "a double click with Ctrl down checks nothing out")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "side", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "side");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(tip).c_str()); }));
    ctx->KeyDown(ImGuiMod_Ctrl);
    ctx->ItemDoubleClick(rowRef(tip).c_str());
    ctx->KeyUp(ImGuiMod_Ctrl);
    GG_CHECK(s.waitIdle());
    ctx->Yield(3);
    GG_CHECK(onBranch(s, "main"));
}

GG_TEST("history", "a double click that starts on a menu does not check out")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "HEAD");
    const std::string below = s.revParse(repo, "HEAD~3");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(below).c_str()); }));
    // The first click closes the row menu (the menu is right of the pointer, the row is not under it); the
    // second one is on a row that got no first click.
    ctx->ItemClick(rowRef(tip).c_str(), ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Copy"); }));
    const ImRect rect = ctx->ItemInfo(rowRef(below).c_str()).RectFull;
    ctx->MouseMoveToPos(ImVec2(rect.Min.x + 30.0f, rect.GetCenter().y));
    ctx->MouseDoubleClick(ImGuiMouseButton_Left);
    GG_CHECK(s.waitIdle());
    ctx->Yield(3);
    GG_CHECK(!s.dialogOpen("Checkout detached", 1.0f));
    GG_CHECK(onBranch(s, "main"));
}

GG_TEST("history", "a double click on a local branch badge checks it out")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"branch", "one", "HEAD~2"});
    s.git(repo, {"branch", "two", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "one");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "one") && badgeShown(s, tip, "two"); }));
    doubleClickBadge(s, tip, "two");
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "two"); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Detached"));
}

GG_TEST("history", "a double click on a remote branch badge makes or checks out the local branch")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string first = s.revParse(repo, "origin/main~1");
    const std::string second = s.revParse(repo, "origin/main~2");
    s.git(repo, {"update-ref", "refs/remotes/origin/topic", first});
    s.git(repo, {"update-ref", "refs/remotes/origin/other", second});
    // The local branch sits elsewhere: on the same commit it would share one pill with origin/other.
    s.git(repo, {"branch", "other", first});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, first, "origin/topic") && badgeShown(s, second, "origin/other"); }));
    // With a local branch of the short name: it is checked out.
    doubleClickBadge(s, second, "origin/other");
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "other"); }));
    s.settle(); // HEAD can move before the switch job ends; a double click while busy does nothing
    waitOutDoubleClick(s);
    // Without: the Create branch dialog opens with the short name as the name.
    doubleClickBadge(s, first, "origin/topic");
    GG_REQUIRE(s.dialogOpen("Create branch"));
    s.dialogButton("Create branch", "Create");
    GG_CHECK(s.waitUntil([&] { return s.session()->snapshot()->findBranch("topic") != nullptr; }));
    GG_CHECK_STR_EQ(s.revParse(repo, "topic"), first);
}

GG_TEST("history", "a double click on a remote badge that is ahead moves the local branch, then checks it out")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string first = s.revParse(repo, "origin/main~1");
    const std::string second = s.revParse(repo, "origin/main~2");
    const std::string split = s.gitOut(repo, {"commit-tree", "-m", "Split", second + "^{tree}", "-p", second});
    s.git(repo, {"update-ref", "refs/remotes/origin/ahead", first});
    s.git(repo, {"update-ref", "refs/remotes/origin/split", first});
    s.git(repo, {"branch", "ahead", second});
    s.git(repo, {"branch", "split", split});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, first, "origin/ahead"); }));
    // The local branch is strictly behind: it moves to the remote commit and is checked out.
    doubleClickBadge(s, first, "origin/ahead");
    // The switch and the fast-forward are two git steps: wait for the final state, not only the branch.
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "ahead") && s.revParse(repo, "ahead") == first; }));
    GG_CHECK_STR_EQ(s.revParse(repo, "ahead"), first);
    GG_CHECK_STR_EQ(s.head(repo), first);
    s.settle();
    GG_CHECK(s.statusPorcelain(repo).empty());
    waitOutDoubleClick(s);
    // The local branch has diverged: it is only checked out and stays where it is.
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, first, "origin/split"); }));
    doubleClickBadge(s, first, "origin/split");
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "split"); }));
    GG_CHECK_STR_EQ(s.revParse(repo, "split"), split);
}

GG_TEST("history", "a remote branch shows as one pill: the short name and @remote")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    const std::string tip = s.revParse(repo, "origin/main");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "origin/main"); }));
    GG_CHECK(std::string(badgeItem(s, tip, "origin/main").DebugLabel).find("main@origin") != std::string::npos);
}

namespace {

// The text of a badge: its label without the ID.
std::string badgeText(Scenario& s, const std::string& hex, const std::string& name)
{
    const std::string label = badgeItem(s, hex, name).DebugLabel;
    return label.substr(0, label.find("###"));
}

bool endsWith(const std::string& text, const std::string& tail)
{
    return text.size() >= tail.size() && text.compare(text.size() - tail.size(), tail.size(), tail) == 0;
}

} // namespace

GG_TEST("history", "a branch and its remotes on one commit share one pill")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"remote", "add", "upstream", "file:///nonexistent/upstream.git"});
    const std::string tip = s.revParse(repo, "main");
    s.git(repo, {"update-ref", "refs/remotes/origin/main", tip});
    s.git(repo, {"update-ref", "refs/remotes/upstream/main", tip});
    s.git(repo, {"checkout", "-q", "--detach", "HEAD~1"}); // the checked-out branch cannot be hidden
    GG_REQUIRE(s.openRepository(repo));
    s.showPanel("Branches");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "main"); }));
    // One pill, with the local branch as its target.
    GG_CHECK(!badgeShown(s, tip, "origin/main"));
    GG_CHECK(!badgeShown(s, tip, "upstream/main"));
    GG_CHECK(endsWith(badgeText(s, tip, "main"), "main@origin@upstream"));
    // Without the local branch the pill stays and the tracked remote branch is its target. The menu item of the row
    // would hide the remote-tracking refs too, so only the local ref is hidden.
    s.session()->history().toggleRef("refs/heads/main", false);
    // The test engine still reports a removed item for a frame or two: wait for the whole new state.
    GG_CHECK(s.waitUntil([&] {
        return badgeShown(s, tip, "origin/main") && !badgeShown(s, tip, "main") &&
            endsWith(badgeText(s, tip, "origin/main"), "main@origin@upstream");
    }));
    GG_CHECK(!badgeShown(s, tip, "upstream/main"));
}

GG_TEST("history", "a remote-only pill acts as the tracked remote branch")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"remote", "add", "upstream", "file:///nonexistent/upstream.git"});
    const std::string remoteTip = s.revParse(repo, "origin/main");
    s.git(repo, {"update-ref", "refs/remotes/upstream/main", remoteTip});
    GG_REQUIRE(s.openRepository(repo));
    // The local branch is ahead, elsewhere, and tracks origin/main.
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, remoteTip, "origin/main"); }));
    GG_CHECK(!badgeShown(s, remoteTip, "upstream/main"));
    GG_CHECK(endsWith(badgeText(s, remoteTip, "origin/main"), "main@origin@upstream"));
    // Another tracked branch moves the target.
    s.git(repo, {"branch", "-u", "upstream/main", "main"});
    // The test engine still reports a removed item for a frame or two: wait for the whole new state.
    GG_CHECK(s.waitUntil([&] {
        return badgeShown(s, remoteTip, "upstream/main") && !badgeShown(s, remoteTip, "origin/main") &&
            endsWith(badgeText(s, remoteTip, "upstream/main"), "main@origin@upstream");
    }));
}

GG_TEST("history", "a click on a merged pill acts on the local branch")
{
    const fs::path repo = s.fixture(Recipe::WithRemote);
    s.git(repo, {"branch", "topic", "main~1"});
    s.git(repo, {"update-ref", "refs/remotes/origin/topic", s.revParse(repo, "main~1")});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "topic");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "topic"); }));
    clickBadge(s, tip, "topic", ImGuiMouseButton_Right);
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//$FOCUSED/Rename..."); }));
    GG_CHECK(!s.itemExists("//$FOCUSED/Delete remote..."));
    ctx->KeyPress(ImGuiKey_Escape);
    waitOutDoubleClick(s);
    GG_CHECK(!onBranch(s, "topic"));
    doubleClickBadge(s, tip, "topic");
    GG_CHECK(s.waitUntil([&] { return onBranch(s, "topic"); }));
}

GG_TEST("history", "a double click on a tag badge asks, then detaches")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"tag", "v1", "HEAD~2"});
    GG_REQUIRE(s.openRepository(repo));
    const std::string tip = s.revParse(repo, "v1");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, tip, "v1"); }));
    doubleClickBadge(s, tip, "v1");
    GG_REQUIRE(s.dialogOpen("Checkout detached"));
    GG_CHECK(onBranch(s, "main"));
    s.dialogButton("Checkout detached", "Checkout");
    GG_CHECK(s.waitUntil([&] { return detachedAt(s, tip); }));
}

GG_TEST("history", "the Check out menu has Detached and detaches without a dialog")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string commit = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(commit).c_str()); }));
    s.contextMenu(rowRef(commit).c_str(), "Check out/Detached");
    GG_CHECK(s.waitUntil([&] { return detachedAt(s, commit); }));
    GG_CHECK(!s.dialogOpen("Checkout detached", 0.5f));
}

GG_TEST("history", "the commit menu uses git words")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string commit = s.revParse(repo, "HEAD~1");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(commit).c_str()); }));
    ctx->ItemClick(rowRef(commit).c_str(), ImGuiMouseButton_Right);
    ctx->Yield(2);
    GG_CHECK(s.itemExists("//$FOCUSED/Discard commit..."));
    GG_CHECK(s.itemExists("//$FOCUSED/Edit commit (checkout detached)"));
    // Every item exists and each one is below the one before.
    const char* labels[] = {"New", "Check out", "Create branch...", "Create tag...", "Move branch",
        "Merge into HEAD...", "Rebase onto...", "Interactive rebase...", "Reset to here...###reset_here",
        "Interactive rebase selection...", "Cherry-pick###cherry_pick", "Cherry-pick (no commit)###cherry_pick_no_commit",
        "Revert###revert", "Revert (no commit)###revert_no_commit", "Edit commit (checkout detached)", "Duplicate",
        "Squash...", "Split...", "Simplify parents", "Discard commit...", "Go to child", "Go to parent", "Filter by author",
        "Copy"};
    float last = -1.0f;
    for (const char* label : labels) {
        const ImGuiTestItemInfo info = ctx->ItemInfo((std::string("//$FOCUSED/") + label).c_str(), ImGuiTestOpFlags_NoError);
        GG_CHECK(info.ID != 0);
        GG_CHECK(std::string(info.DebugLabel).find(std::string(label).substr(0, std::string(label).find("###"))) == 0);
        GG_CHECK(info.RectFull.Min.y > last);
        last = info.RectFull.Min.y;
    }
    ctx->KeyPress(ImGuiKey_Escape);
}

GG_TEST("history", "the HEAD button selects the HEAD commit")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    const std::string head = s.revParse(repo, "HEAD");
    const std::string other = s.revParse(repo, "HEAD~2");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(other).c_str()); }));
    ctx->ItemClick(rowRef(other).c_str());
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), other);
    GG_CHECK(!(ctx->ItemInfo("//History/HEAD##hist_head").ItemFlags & ImGuiItemFlags_Disabled));
    const int reveals = s.session()->history().revealCalls();
    ctx->ItemClick("//History/HEAD##hist_head");
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == head; }));
    GG_CHECK(s.session()->history().revealCalls() == reveals + 1);
}

GG_TEST("history", "the HEAD button is disabled while HEAD has no commit")
{
    const fs::path repo = s.fixture(Recipe::Unborn);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists("//History/HEAD##hist_head"); }));
    const std::string selected = s.session()->selection().id.hex();
    const int reveals = s.session()->history().revealCalls();
    GG_CHECK(s.clickDisabled("//History/HEAD##hist_head"));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), selected);
    GG_CHECK(s.session()->history().revealCalls() == reveals); // the click reached no handler: no reveal job
    GG_CHECK(s.session()->actions().busy().empty());
}

GG_TEST("history", "Go to parent selects the parent; a merge commit lists both parents")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    GG_REQUIRE(s.openRepository(repo));
    const std::string merge = s.revParse(repo, "main");
    const std::string first = s.revParse(repo, "main^1");
    const std::string second = s.revParse(repo, "main^2");
    GG_REQUIRE(s.expandMerge(merge));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(merge).c_str()) && s.itemExists(rowRef(first).c_str()); }));
    // A commit with one parent: a plain item.
    s.contextMenu(rowRef(first).c_str(), "Go to parent");
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == s.revParse(repo, "main~2"); }));
    // A merge: a submenu with one item per parent.
    s.contextMenu(rowRef(merge).c_str(), ("Go to parent/###go_" + first).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == first; }));
    s.contextMenu(rowRef(merge).c_str(), ("Go to parent/###go_" + second).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == second; }));
    // A root commit has no parent.
    const std::string root = s.revParse(repo, "main~3");
    ctx->ItemClick(rowRef(root).c_str(), ImGuiMouseButton_Right);
    ctx->Yield(2);
    const std::string selected = s.session()->selection().id.hex();
    GG_CHECK(s.clickDisabled("//$FOCUSED/Go to parent"));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), selected);
}

GG_TEST("history", "Go to parent reveals a parent hidden in a collapsed merge")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    // Without its branch the second parent has no ref: the collapsed merge hides it.
    const std::string merge = s.revParse(repo, "main");
    const std::string second = s.revParse(repo, "main^2");
    s.git(repo, {"branch", "-q", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    GG_REQUIRE(s.waitUntil([&] { return history.row(Oid::fromHex(merge)) != nullptr && !history.loading(); }));
    GG_REQUIRE(history.row(Oid::fromHex(merge))->collapsed);
    GG_REQUIRE(history.row(Oid::fromHex(second)) == nullptr);
    s.contextMenu(rowRef(merge).c_str(), ("Go to parent/###go_" + second).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == second; }));
    GG_CHECK(history.row(Oid::fromHex(second)) != nullptr);
    GG_CHECK(!history.row(Oid::fromHex(merge))->collapsed);
}

namespace {

// A fresh walk of the open repository (merges collapsed, first batch of one row) and a reveal of `target`.
struct RevealRun {
    ggui::core::HistoryRevealResult result;
    ggui::core::HistoryRevealResult again; // a second reveal of the same target on the same state
    std::vector<ggui::core::HistoryRow> rows;
    size_t rowsAfterFirst = 0;
    bool complete = false; // the walk reached the end of the history
};

RevealRun revealCore(Scenario& s, const fs::path& repo, const std::string& target)
{
    RevealRun run;
    const auto handle = gg::git2::openRepository(repo);
    ggui::core::HistoryState state;
    const auto emit = [&](std::shared_ptr<ggui::core::HistoryBatch> b) {
        run.rows.insert(run.rows.end(), b->rows.begin(), b->rows.end());
    };
    ggui::core::historyStart(handle.get(), state, 1, ggui::core::HistoryScope{}, s.session()->snapshot(), 1,
        gg::CancelToken::none(), emit);
    run.result = ggui::core::historyReveal(handle.get(), state, Oid::fromHex(target), gg::CancelToken::none(), emit);
    run.rowsAfterFirst = run.rows.size();
    run.complete = state.complete;
    run.again = ggui::core::historyReveal(handle.get(), state, Oid::fromHex(target), gg::CancelToken::none(), emit);
    return run;
}

} // namespace

GG_TEST("history", "a cancelled reveal sends the pending rows: Show more leaves no gap")
{
    const fs::path repo = s.largeFixture();
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return !s.session()->history().loading() && s.session()->snapshot(); }, 60.0f));
    const auto handle = gg::git2::openRepository(repo);
    ggui::core::HistoryState state;
    std::vector<std::shared_ptr<ggui::core::HistoryBatch>> batches;
    const auto emit = [&](std::shared_ptr<ggui::core::HistoryBatch> b) { batches.push_back(std::move(b)); };
    const auto seen = [&] {
        size_t n = 0;
        for (const auto& b : batches)
            n += b->rows.size();
        return n;
    };
    // The first page ends inside a batch, so the reveal starts with an empty pending batch.
    ggui::core::historyStart(handle.get(), state, 1, ggui::core::HistoryScope{}, s.session()->snapshot(), 250,
        gg::CancelToken::none(), emit);
    GG_CHECK_EQ(seen(), static_cast<size_t>(state.emitted));

    // The reveal never finds its target. The first full batch (2000 rows) cancels the token. The walk
    // throws at its next check of the work counter, so rows stay in the pending batch at the throw.
    const gg::CancelToken token;
    size_t sentAfterCancel = 0;
    bool cancelled = false;
    try {
        ggui::core::historyReveal(handle.get(), state, Oid::fromHex(std::string(40, 'f')), token,
            [&](std::shared_ptr<ggui::core::HistoryBatch> b) {
                if (token.cancelled())
                    sentAfterCancel += b->rows.size();
                batches.push_back(b);
                token.cancel();
            });
    } catch (const gg::Cancelled&) {
        cancelled = true;
    }
    GG_CHECK(cancelled);
    GG_CHECK(sentAfterCancel > 0); // the flush at the throw sent the pending rows

    ggui::core::historyContinue(handle.get(), state, state.emitted + 500, gg::CancelToken::none(), emit);
    GG_CHECK_EQ(seen(), static_cast<size_t>(state.emitted));
    std::set<std::string> ids;
    size_t i = 0;
    for (const auto& b : batches)
        for (const auto& row : b->rows) {
            GG_CHECK(ids.insert(row.id.hex()).second);
            GG_CHECK(i < state.order.size() && row.id == state.order[i]);
            ++i;
        }
}

GG_TEST("history", "Reveal reports the collapsed merge that hides a commit")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string merge = s.revParse(repo, "main");
    const std::string side = s.revParse(repo, "feature~1");
    // Without its branch the merged side has no ref: the collapsed merge hides it.
    s.git(repo, {"branch", "-q", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    const RevealRun run = revealCore(s, repo, side);
    GG_CHECK(!run.result.found);
    GG_CHECK_STR_EQ(run.result.hiddenBy.hex(), merge);
    GG_CHECK(!run.complete); // the walk stops at the hidden commit
    GG_CHECK(!run.again.found);
    GG_CHECK_STR_EQ(run.again.hiddenBy.hex(), merge);
    GG_CHECK_EQ(run.rows.size(), run.rowsAfterFirst);
    for (const auto& row : run.rows)
        GG_CHECK(row.id.hex() != side);
}

GG_TEST("history", "Reveal of a visible commit below a collapsed merge is found")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string below = s.revParse(repo, "main~3");
    s.git(repo, {"branch", "-q", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->history().loading() == false && s.session()->snapshot(); }));
    const RevealRun run = revealCore(s, repo, below);
    GG_CHECK(run.result.found);
    GG_CHECK(run.result.hiddenBy.isNull());
    GG_CHECK(std::any_of(run.rows.begin(), run.rows.end(), [&](const auto& row) { return row.id.hex() == below; }));
}

namespace {

// Whether a notice says that a commit is outside the history scope.
bool scopeNotice(Scenario& s)
{
    return std::any_of(s.app.toasts().begin(), s.app.toasts().end(),
        [](const auto& t) { return t.message.find("is not in the current history scope") != std::string::npos; });
}

} // namespace

GG_TEST("history", "Reveal expands the collapsed merge that hides a commit")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string merge = s.revParse(repo, "main");
    const std::string side = s.revParse(repo, "feature~1");
    s.git(repo, {"branch", "-q", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    GG_REQUIRE(findRow(s, merge)->collapsed);
    GG_REQUIRE(findRow(s, side) == nullptr);
    s.session()->revealCommit(Oid::fromHex(side));
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == side; }));
    GG_CHECK(findRow(s, side) != nullptr);
    GG_CHECK(!findRow(s, merge)->collapsed);
    GG_CHECK(s.waitIdle());
    GG_CHECK(!scopeNotice(s));
}

GG_TEST("history", "Reveal queued before the expand of the merge that hides its commit is sent again, not answered with a notice")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string merge = s.revParse(repo, "main");
    const std::string side = s.revParse(repo, "feature~1");
    s.git(repo, {"branch", "-q", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    GG_REQUIRE(findRow(s, merge)->collapsed);
    // The reveal is in the queue before the reload of the expand: its answer names a merge that is expanded now.
    s.session()->revealCommit(Oid::fromHex(side));
    s.session()->history().toggleMerge(Oid::fromHex(merge));
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == side; }));
    GG_CHECK(findRow(s, side) != nullptr);
    GG_CHECK(!findRow(s, merge)->collapsed);
    GG_CHECK(s.waitIdle());
    GG_CHECK(!scopeNotice(s));
}

GG_TEST("history", "Reveal of a commit outside the scope still shows the notice")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    // A commit that no ref reaches.
    const std::string orphan = s.gitOut(repo, {"commit-tree", "-m", "Orphan", "HEAD^{tree}"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, s.revParse(repo, "main")) != nullptr && !s.session()->history().loading(); }));
    const auto before = s.session()->selection();
    s.session()->revealCommit(Oid::fromHex(orphan.substr(0, 40)));
    GG_CHECK(s.waitUntil([&] { return scopeNotice(s); }));
    GG_CHECK(s.session()->selection().kind == before.kind && s.session()->selection().id == before.id);
}

GG_TEST("history", "Expanded merge stays expanded after the reveal and a reload")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    const std::string merge = s.revParse(repo, "main");
    const std::string side = s.revParse(repo, "feature~1");
    s.git(repo, {"branch", "-q", "-D", "feature"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, merge) != nullptr && !s.session()->history().loading(); }));
    s.session()->revealCommit(Oid::fromHex(side));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->selection().id.hex() == side; }));
    s.git(repo, {"commit", "-q", "--allow-empty", "-m", "x"});
    const std::string head = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, head) != nullptr && !s.session()->history().loading(); }));
    GG_CHECK(findRow(s, merge) != nullptr && !findRow(s, merge)->collapsed);
    GG_CHECK(findRow(s, side) != nullptr);
}

GG_TEST("history", "Reveal expands nested collapsed merges")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    // Branch b is merged into a, and a into main; no ref is left for a side commit.
    s.git(repo, {"switch", "-q", "-c", "a"});
    s.commitFile(repo, "a1.txt", "a1\n", "A 1");
    s.git(repo, {"switch", "-q", "-c", "b"});
    s.commitFile(repo, "b1.txt", "b1\n", "B 1");
    const std::string target = s.revParse(repo, "b");
    s.git(repo, {"switch", "-q", "a"});
    s.commitFile(repo, "a2.txt", "a2\n", "A 2");
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "Merge b", "b"});
    const std::string inner = s.revParse(repo, "a");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(repo, "main2.txt", "m2\n", "Main 2");
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "Merge a", "a"});
    const std::string outer = s.revParse(repo, "main");
    s.git(repo, {"branch", "-q", "-D", "a", "b"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, outer) != nullptr && !s.session()->history().loading(); }));
    GG_REQUIRE(findRow(s, target) == nullptr);
    s.session()->revealCommit(Oid::fromHex(target));
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == target; }));
    GG_CHECK(findRow(s, target) != nullptr);
    GG_CHECK(findRow(s, outer) != nullptr && !findRow(s, outer)->collapsed);
    GG_CHECK(findRow(s, inner) != nullptr && !findRow(s, inner)->collapsed);
}

namespace {

// One commit of a fast-import stream; the author and committer time is `time` (the same for all commits by default).
std::string importCommit(const std::string& ref, int mark, const std::string& name, int from, int merge,
    std::int64_t time = 1700000000)
{
    const std::string when = std::to_string(time) + " +0000\n";
    std::string out = "commit " + ref + "\nmark :" + std::to_string(mark) + "\n";
    out += "author Test User <test@example.com> " + when;
    out += "committer Test User <test@example.com> " + when;
    out += "data " + std::to_string(name.size()) + "\n" + name + "\n";
    if (from)
        out += "from :" + std::to_string(from) + "\n";
    if (merge)
        out += "merge :" + std::to_string(merge) + "\n";
    return out + "\n";
}

} // namespace

GG_TEST("history", "commits with equal times: each commit comes after all of its children")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    // s <- b1 (branch x); s <- a3 <- a2 <- a1 <- m (main, second parent b1). All times are equal.
    std::string stream = importCommit("refs/heads/main", 1, "s", 0, 0);
    stream += importCommit("refs/heads/x", 2, "b1", 1, 0);
    stream += importCommit("refs/heads/main", 3, "a3", 1, 0);
    stream += importCommit("refs/heads/main", 4, "a2", 3, 0);
    stream += importCommit("refs/heads/main", 5, "a1", 4, 0);
    stream += importCommit("refs/heads/main", 6, "m", 5, 2);
    s.git(repo, {"fast-import", "--quiet"}, stream);
    s.git(repo, {"symbolic-ref", "HEAD", "refs/heads/main"});
    s.git(repo, {"reset", "-q", "--hard"});
    const std::string sId = s.revParse(repo, "main~4");
    const std::string a3 = s.revParse(repo, "main~3");
    const std::string a2 = s.revParse(repo, "main~2");
    const std::string a1 = s.revParse(repo, "main~1");
    const std::string m = s.revParse(repo, "main");
    const std::string b1 = s.revParse(repo, "x");
    s.git(repo, {"update-ref", "refs/remotes/origin/main", a1});
    GG_REQUIRE(s.openRepository(repo));

    const auto handle = gg::git2::openRepository(repo);
    ggui::core::HistoryState state;
    std::vector<ggui::core::HistoryRow> rows;
    const auto emit = [&](std::shared_ptr<ggui::core::HistoryBatch> b) {
        rows.insert(rows.end(), b->rows.begin(), b->rows.end());
    };
    ggui::core::HistoryScope scope;
    scope.mergesCollapsed = false;
    ggui::core::historyStart(handle.get(), state, 1, scope, s.session()->snapshot(), 1000, gg::CancelToken::none(), emit);
    GG_REQUIRE(state.complete);

    const std::map<std::string, std::string> names{{sId, "s"}, {a3, "a3"}, {a2, "a2"}, {a1, "a1"}, {m, "m"}, {b1, "b1"}};
    std::string order;
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < rows.size(); ++i) {
        index[rows[i].id.hex()] = i;
        order += (names.count(rows[i].id.hex()) ? names.at(rows[i].id.hex()) : rows[i].id.hex()) + " ";
    }
    spdlog::info("equal times: row order {}", order);
    GG_CHECK_EQ(rows.size(), size_t(6));

    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        size_t edges = 0;
        for (const auto& line : row.lines)
            if (line.fromPos == 1 && line.toPos == 2)
                ++edges;
        for (const auto& p : row.parents) {
            const auto it = index.find(p.hex());
            if (it != index.end())
                GG_CHECK(it->second > i); // the parent comes after its child
        }
        GG_CHECK_EQ(edges, row.parents.size()); // one graph edge for each parent
    }
    for (const auto& row : rows) {
        const std::string hex = row.id.hex();
        const bool expected = hex == sId || hex == a3 || hex == a2 || hex == a1;
        GG_CHECK_EQ(row.published, expected);
    }
}

namespace {

// Imports a fast-import stream into the empty repository `repo` and checks out main.
void importMain(Scenario& s, const fs::path& repo, const std::string& stream)
{
    s.git(repo, {"fast-import", "--quiet"}, stream);
    s.git(repo, {"symbolic-ref", "HEAD", "refs/heads/main"});
    s.git(repo, {"reset", "-q", "--hard"});
}

// A walk of the open repository: all rows, in the order of the walk. The first call asks for `pageSize` rows and each
// next call asks for `pageSize` more. Returns whether the walk reached the end of the history.
bool walkRows(Scenario& s, const fs::path& repo, const ggui::core::HistoryScope& scope, int pageSize,
    ggui::core::HistoryState& state, std::vector<ggui::core::HistoryRow>& rows)
{
    const auto handle = gg::git2::openRepository(repo);
    const auto emit = [&](std::shared_ptr<ggui::core::HistoryBatch> b) {
        rows.insert(rows.end(), b->rows.begin(), b->rows.end());
    };
    ggui::core::historyStart(handle.get(), state, 1, scope, s.session()->snapshot(), pageSize, gg::CancelToken::none(), emit);
    for (int guard = 0; !state.complete && guard < 100; ++guard)
        ggui::core::historyContinue(handle.get(), state, state.emitted + pageSize, gg::CancelToken::none(), emit);
    return state.complete;
}

// The ids of `rows` as names ("c1 c2 ..."; an id without a name stays a hex string).
std::string orderOf(const std::vector<ggui::core::HistoryRow>& rows, const std::map<std::string, std::string>& names)
{
    std::string order;
    for (const auto& row : rows)
        order += (names.count(row.id.hex()) ? names.at(row.id.hex()) : row.id.hex()) + " ";
    return order;
}

// Each parent is below its child, and each row has one graph edge for each parent (merges are expanded).
void checkChildrenFirst([[maybe_unused]] ImGuiTestContext* ctx, const std::vector<ggui::core::HistoryRow>& rows)
{
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < rows.size(); ++i)
        index[rows[i].id.hex()] = i;
    for (size_t i = 0; i < rows.size(); ++i) {
        size_t edges = 0;
        for (const auto& line : rows[i].lines)
            if (line.fromPos == 1 && line.toPos == 2)
                ++edges;
        for (const auto& p : rows[i].parents) {
            const auto it = index.find(p.hex());
            if (it != index.end())
                GG_CHECK(it->second > i); // the parent comes after its child
        }
        GG_CHECK_EQ(edges, rows[i].parents.size());
    }
}

// p is the parent of c and d; c is `gap` seconds older than p. Tips: main = c, y = d. The old time order puts p
// first when d is newer than p and c is older than p.
std::string skewStream(std::int64_t gap)
{
    const std::int64_t base = 1700000000;
    std::string stream = importCommit("refs/heads/main", 1, "s", 0, 0, base);
    stream += importCommit("refs/heads/main", 2, "p", 1, 0, base + 10000);
    stream += importCommit("refs/heads/main", 3, "c", 2, 0, base + 10000 - gap);
    stream += importCommit("refs/heads/y", 4, "d", 2, 0, base + 10600);
    return stream;
}

} // namespace

GG_TEST("history", "a child 10 minutes older than its parent: each commit comes after all of its children")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    importMain(s, repo, skewStream(600));
    const std::map<std::string, std::string> names{{s.revParse(repo, "main~2"), "s"}, {s.revParse(repo, "main~1"), "p"},
        {s.revParse(repo, "main"), "c"}, {s.revParse(repo, "y"), "d"}};
    GG_REQUIRE(s.openRepository(repo));

    ggui::core::HistoryState state;
    std::vector<ggui::core::HistoryRow> rows;
    ggui::core::HistoryScope scope;
    scope.mergesCollapsed = false;
    GG_REQUIRE(walkRows(s, repo, scope, 1000, state, rows));
    spdlog::info("small skew: row order {}", orderOf(rows, names));
    GG_CHECK_EQ(rows.size(), size_t(4));
    checkChildrenFirst(ctx, rows);
}

GG_TEST("history", "a child older than the clock skew slack: the walk completes (the order is not defined)")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    // The documented residual case: a child that is more than kClockSkewSlack older than its parent can come after
    // the parent. The test checks only that the walk completes and shows each commit once; it does not check the order.
    importMain(s, repo, skewStream(7200));
    GG_REQUIRE(s.openRepository(repo));

    ggui::core::HistoryState state;
    std::vector<ggui::core::HistoryRow> rows;
    ggui::core::HistoryScope scope;
    scope.mergesCollapsed = false;
    GG_CHECK(walkRows(s, repo, scope, 1000, state, rows));
    GG_CHECK_EQ(rows.size(), size_t(4));
    std::set<std::string> ids;
    for (const auto& row : rows)
        ids.insert(row.id.hex());
    GG_CHECK_EQ(ids.size(), size_t(4));
}

GG_TEST("history", "commits with equal times below a collapsed merge: the merge hides them and reveal names it")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    // s <- b1 <- b2 (branch x, deleted below); s <- a3 <- a2 <- a1 <- m (main, second parent b2). All times are equal.
    std::string stream = importCommit("refs/heads/main", 1, "s", 0, 0);
    stream += importCommit("refs/heads/x", 2, "b1", 1, 0);
    stream += importCommit("refs/heads/x", 3, "b2", 2, 0);
    stream += importCommit("refs/heads/main", 4, "a3", 1, 0);
    stream += importCommit("refs/heads/main", 5, "a2", 4, 0);
    stream += importCommit("refs/heads/main", 6, "a1", 5, 0);
    stream += importCommit("refs/heads/main", 7, "m", 6, 3);
    importMain(s, repo, stream);
    const std::string b1 = s.revParse(repo, "x~1");
    const std::string b2 = s.revParse(repo, "x");
    const std::string m = s.revParse(repo, "main");
    // Without its branch the side has no ref: the collapsed merge hides b1 and b2.
    s.git(repo, {"update-ref", "-d", "refs/heads/x"});
    GG_REQUIRE(s.openRepository(repo));

    ggui::core::HistoryState state;
    std::vector<ggui::core::HistoryRow> rows;
    GG_REQUIRE(walkRows(s, repo, ggui::core::HistoryScope{}, 1000, state, rows));
    GG_CHECK_EQ(rows.size(), size_t(5)); // s, a3, a2, a1, m
    for (const auto& row : rows) {
        GG_CHECK(row.id.hex() != b1);
        GG_CHECK(row.id.hex() != b2);
        if (row.id.hex() == m)
            GG_CHECK(row.collapsed);
    }
    // The count of hidden commits comes after the row of the merge, in the state (and in a later batch).
    GG_CHECK_EQ(state.collapsedCount[Oid::fromHex(m)], 2);
    for (const std::string& hidden : {b1, b2}) {
        const auto it = state.hiddenBy.find(Oid::fromHex(hidden));
        GG_REQUIRE(it != state.hiddenBy.end());
        GG_CHECK_STR_EQ(it->second.hex(), m);
    }

    for (const std::string& hidden : {b1, b2}) {
        const RevealRun run = revealCore(s, repo, hidden);
        GG_CHECK(!run.result.found);
        GG_CHECK_STR_EQ(run.result.hiddenBy.hex(), m);
        GG_CHECK(!run.again.found);
        GG_CHECK_STR_EQ(run.again.hiddenBy.hex(), m);
    }
}

GG_TEST("history", "many tips with equal times: each commit comes after all of its children, published follows origin/main")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    // c1 <- c2 <- c3 <- c4 <- c5 (main); t1: c4 <- e1; t2: c2 <- f1 <- f2; t3: c3 <- g1; keep ref: c3 <- k1.
    std::string stream = importCommit("refs/heads/main", 1, "c1", 0, 0);
    stream += importCommit("refs/heads/main", 2, "c2", 1, 0);
    stream += importCommit("refs/heads/main", 3, "c3", 2, 0);
    stream += importCommit("refs/heads/main", 4, "c4", 3, 0);
    stream += importCommit("refs/heads/main", 5, "c5", 4, 0);
    stream += importCommit("refs/heads/t1", 6, "e1", 4, 0);
    stream += importCommit("refs/heads/t2", 7, "f1", 2, 0);
    stream += importCommit("refs/heads/t2", 8, "f2", 7, 0);
    stream += importCommit("refs/heads/t3", 9, "g1", 3, 0);
    stream += importCommit("refs/heads/tmpk", 10, "k1", 3, 0);
    importMain(s, repo, stream);
    const std::string k1 = s.revParse(repo, "tmpk");
    // The keep ref is the only ref of k1; the default history scope shows the keep refs.
    s.git(repo, {"update-ref", "refs/gg/keep/" + k1, k1});
    s.git(repo, {"update-ref", "-d", "refs/heads/tmpk"});
    const std::string c1 = s.revParse(repo, "main~4");
    const std::string c2 = s.revParse(repo, "main~3");
    const std::string c3 = s.revParse(repo, "main~2");
    s.git(repo, {"update-ref", "refs/remotes/origin/main", c3});
    const std::map<std::string, std::string> names{{c1, "c1"}, {c2, "c2"}, {c3, "c3"}, {s.revParse(repo, "main~1"), "c4"},
        {s.revParse(repo, "main"), "c5"}, {s.revParse(repo, "t1"), "e1"}, {s.revParse(repo, "t2~1"), "f1"},
        {s.revParse(repo, "t2"), "f2"}, {s.revParse(repo, "t3"), "g1"}, {k1, "k1"}};
    GG_REQUIRE(s.openRepository(repo));

    ggui::core::HistoryState state;
    std::vector<ggui::core::HistoryRow> rows;
    ggui::core::HistoryScope scope;
    scope.mergesCollapsed = false;
    GG_REQUIRE(walkRows(s, repo, scope, 1000, state, rows));
    spdlog::info("many tips: row order {}", orderOf(rows, names));
    GG_CHECK_EQ(rows.size(), size_t(10));
    checkChildrenFirst(ctx, rows);
    for (const auto& row : rows) {
        const std::string hex = row.id.hex();
        GG_CHECK_EQ(row.published, hex == c1 || hex == c2 || hex == c3);
    }
}

GG_TEST("history", "commits with equal times: pages of 2 rows and of 1 row give the order of one large call")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    // s <- b1 (branch x); s <- a3 <- a2 <- a1 <- m (main, second parent b1). All times are equal.
    std::string stream = importCommit("refs/heads/main", 1, "s", 0, 0);
    stream += importCommit("refs/heads/x", 2, "b1", 1, 0);
    stream += importCommit("refs/heads/main", 3, "a3", 1, 0);
    stream += importCommit("refs/heads/main", 4, "a2", 3, 0);
    stream += importCommit("refs/heads/main", 5, "a1", 4, 0);
    stream += importCommit("refs/heads/main", 6, "m", 5, 2);
    importMain(s, repo, stream);
    GG_REQUIRE(s.openRepository(repo));

    ggui::core::HistoryScope scope;
    scope.mergesCollapsed = false;
    ggui::core::HistoryState wholeState;
    std::vector<ggui::core::HistoryRow> whole;
    GG_REQUIRE(walkRows(s, repo, scope, 1000, wholeState, whole));
    GG_REQUIRE(whole.size() == 6);
    for (const int pageSize : {2, 1}) {
        ggui::core::HistoryState state;
        std::vector<ggui::core::HistoryRow> rows;
        GG_CHECK(walkRows(s, repo, scope, pageSize, state, rows));
        GG_REQUIRE(rows.size() == whole.size());
        for (size_t i = 0; i < rows.size(); ++i)
            GG_CHECK_STR_EQ(rows[i].id.hex(), whole[i].id.hex());
        checkChildrenFirst(ctx, rows);
    }
}

GG_TEST("history", "Go to child selects the child; it is disabled without a child; two children give a submenu")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    GG_REQUIRE(s.openRepository(repo));
    const std::string merge = s.revParse(repo, "main");
    GG_REQUIRE(s.expandMerge(merge));
    const std::string feature = s.revParse(repo, "main^2");
    const std::string fork = s.revParse(repo, "main~3"); // Base: Main 1 and Feature 1 start from it
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(merge).c_str()) && s.itemExists(rowRef(fork).c_str()); }));
    // One child: a plain item.
    s.contextMenu(rowRef(feature).c_str(), "Go to child");
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == merge; }));
    // No child: disabled.
    ctx->ItemClick(rowRef(merge).c_str(), ImGuiMouseButton_Right);
    ctx->Yield(2);
    const std::string selected = s.session()->selection().id.hex();
    GG_CHECK(s.clickDisabled("//$FOCUSED/Go to child"));
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), selected);
    // Two children: a submenu.
    const std::string side = s.revParse(repo, "feature~1");
    const std::string mainSide = s.revParse(repo, "main~2");
    GG_REQUIRE(s.waitUntil([&] { return findRow(s, side) != nullptr && findRow(s, mainSide) != nullptr; }));
    s.contextMenu(rowRef(fork).c_str(), ("Go to child/###go_" + side).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == side; }));
    s.contextMenu(rowRef(fork).c_str(), ("Go to child/###go_" + mainSide).c_str());
    GG_CHECK(s.waitUntil([&] { return s.session()->selection().id.hex() == mainSide; }));
}

GG_TEST("history", "Filter by author leaves the commits of that author")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "other.txt", "x\n");
    s.git(repo, {"add", "other.txt"});
    s.git(repo, {"commit", "-q", "--author=Other Author <other@example.com>", "-m", "Add a file"});
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    const std::string head = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(head).c_str()); }));
    GG_CHECK_STR_EQ(findRow(s, head)->author, "Other Author");
    const std::string mine = s.revParse(repo, "HEAD~1");
    const std::string mineAuthor = findRow(s, mine)->author;
    GG_CHECK(mineAuthor != "Other Author");
    s.contextMenu(rowRef(head).c_str(), "Filter by author");
    GG_CHECK(s.waitUntil([&] { return history.visibleIds().size() == 1; }));
    GG_CHECK_STR_EQ(history.filterText(), "Other Author");
    GG_CHECK_STR_EQ(history.visibleIds()[0].hex(), head);
    // The other author: every other row stays.
    ctx->ItemInputValue("//History/##hist_filter", "");
    GG_REQUIRE(s.waitUntil([&] { return history.visibleIds().size() == history.rows().size(); }));
    s.contextMenu(rowRef(mine).c_str(), "Filter by author");
    GG_CHECK(s.waitUntil([&] { return history.visibleIds().size() + 1 == history.rows().size(); }));
    GG_CHECK_STR_EQ(history.filterText(), mineAuthor);
    for (const auto& id : history.visibleIds())
        GG_CHECK(id.hex() != head);
}

GG_TEST("history", "Filter by author escapes a comma in the name")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.write(repo, "other.txt", "x\n");
    s.git(repo, {"add", "other.txt"});
    s.git(repo, {"commit", "-q", "--author=Doe, Jane <jane@example.com>", "-m", "Add a file"});
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    const std::string head = s.revParse(repo, "HEAD");
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(head).c_str()); }));
    GG_CHECK_STR_EQ(findRow(s, head)->author, "Doe, Jane");
    s.contextMenu(rowRef(head).c_str(), "Filter by author");
    GG_CHECK(s.waitUntil([&] { return history.visibleIds().size() == 1; }));
    GG_CHECK_STR_EQ(history.filterText(), "Doe\\, Jane");
    GG_CHECK_STR_EQ(history.visibleIds()[0].hex(), head);
}

GG_TEST("history", "a Shift range of thousands of commits keeps the frames quick, with the row menu closed and open")
{
    const fs::path repo = s.fixture(Recipe::Empty);
    constexpr int kCommits = 10000;
    std::string stream;
    for (int i = 1; i <= kCommits; ++i)
        stream += importCommit("refs/heads/main", i, "c" + std::to_string(i), i - 1, 0, 1700000000 + i);
    importMain(s, repo, stream);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    // Load the pages one after the other until all commits are in the list.
    for (int guard = 0; guard < 20 && history.rows().size() < static_cast<size_t>(kCommits); ++guard) {
        GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 60.0f));
        const size_t before = history.rows().size();
        ctx->ScrollToBottom(s.child("//History", "##hist_table").c_str());
        ctx->ItemClick("//History/**/###hist_load_more");
        GG_REQUIRE(s.waitUntil([&] { return history.rows().size() > before; }, 60.0f));
    }
    GG_REQUIRE(s.waitUntil([&] { return !history.loading(); }, 60.0f));
    GG_REQUIRE(history.rows().size() >= static_cast<size_t>(kCommits));
    const std::string last = history.rows().back().id.hex();
    ctx->ScrollToTop(s.child("//History", "##hist_table").c_str());
    const std::string first = history.rows().front().id.hex();
    clickRow(s, first);
    ctx->ScrollToBottom(s.child("//History", "##hist_table").c_str());
    clickRow(s, last, ImGuiMod_Shift);
    GG_CHECK_EQ(history.extraSelection().size(), history.rows().size() - 1);
    GG_CHECK_EQ(ggui::selectionShape(*s.session()).count(), history.rows().size());
    // The last rows are in view after the Shift-click (each of them is far in the extra list).
    ctx->Yield(3);
    const auto table = s.child("//History", "##hist_table");

    // The best of 3 windows of the average time of some frames: one stall moves a mean.
    const auto frameMs = [&](int frames) {
        double best = 1e9;
        for (int w = 0; w < 3; ++w) {
            const auto start = std::chrono::steady_clock::now();
            ctx->Yield(frames);
            best = std::min(best,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / frames);
        }
        return best;
    };
    const double closedBottom = frameMs(20);
    ctx->ScrollToTop(table.c_str());
    ctx->Yield(3);
    const double closedTop = frameMs(20);
    // The row menu open on the selection: it asks for the shape of the selection in each frame.
    ctx->ItemClick(rowRef(first).c_str(), ImGuiMouseButton_Right);
    ctx->Yield(2);
    GG_CHECK_EQ(history.extraSelection().size(), history.rows().size() - 1);
    const double open = frameMs(20);
    // The shape of the selection by itself.
    double shapeMs = 1e9;
    for (int w = 0; w < 3; ++w) {
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 5; ++i)
            GG_CHECK_EQ(ggui::selectionShape(*s.session()).count(), history.rows().size());
        shapeMs = std::min(shapeMs,
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 5);
    }
    ctx->LogInfo("range timing: closed at the bottom %.2f ms, closed at the top %.2f ms, open %.2f ms, shape %.2f ms",
        closedBottom, closedTop, open, shapeMs);
    ctx->KeyPress(ImGuiKey_Escape);
    GG_CHECK(closedBottom < timeBudgetMs(30));
    GG_CHECK(closedTop < timeBudgetMs(30));
    GG_CHECK(open < timeBudgetMs(50));
    GG_CHECK(shapeMs < timeBudgetMs(15));
}

GG_TEST("history", "a worktree pill shows the alias of the worktree")
{
    const fs::path repo = s.fixture(Recipe::LinkedWorktrees);
    GG_REQUIRE(s.openRepository(repo));
    const auto snap = s.session()->snapshot();
    const ggui::core::WorktreeInfo* linked = nullptr;
    for (const auto& w : snap->worktrees)
        if (!w.isCurrent && !w.bare && !w.head.isNull() && !linked)
            linked = &w;
    GG_REQUIRE(linked != nullptr);
    const std::string head = linked->head.hex();
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, head, linked->name); }));
    // Without an alias the pill shows the name.
    GG_CHECK(endsWith(badgeText(s, head, linked->name), linked->name));
    s.app.settings().setWorktreeName(s.session()->repoStateKey(), linked->name, "My alias");
    GG_REQUIRE(s.waitUntil([&] { return badgeShown(s, head, linked->name); }));
    GG_CHECK(endsWith(badgeText(s, head, linked->name), "My alias"));
}

namespace {

// Main and a side branch commit in turn, then the side branch merges: the lanes interleave in the list.
// Returns the merge commit.
std::string interleavedLanes(Scenario& s, const fs::path& repo)
{
    s.git(repo, {"switch", "-q", "-c", "side"});
    s.commitFile(repo, "s1.txt", "s1", "side 1");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(repo, "m1.txt", "m1", "main 1");
    s.git(repo, {"switch", "-q", "side"});
    s.commitFile(repo, "s2.txt", "s2", "side 2");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(repo, "m2.txt", "m2", "main 2");
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "Merge side", "side"});
    return s.head(repo);
}

} // namespace

GG_TEST("history", "arrows follow the branch path; Alt+arrows take the next row")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string root = s.revParse(repo, "HEAD~4");
    const std::string merge = interleavedLanes(s, repo);
    const std::string m2 = s.revParse(repo, "main^");
    const std::string m1 = s.revParse(repo, "main^^");
    const std::string s2 = s.revParse(repo, "side");
    const std::string s1 = s.revParse(repo, "side^");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(merge));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(root).c_str()); }));
    const auto& rows = s.session()->history().rows();
    // Precondition: the side commit s2 sits between the main commits m2 and m1.
    const auto indexOf = [&](const std::string& hex) {
        for (size_t i = 0; i < rows.size(); ++i)
            if (rows[i].id.hex() == hex)
                return static_cast<int>(i);
        return -1;
    };
    GG_REQUIRE(indexOf(m1) >= 0 && indexOf(s2) >= 0 && indexOf(m2) >= 0);
    GG_REQUIRE(indexOf(s2) > indexOf(m2) && indexOf(s2) < indexOf(m1));
    const auto selected = [&] { return s.session()->selection().id.hex(); };
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    clickRow(s, m2);
    ctx->KeyPress(ImGuiKey_DownArrow); // main 2 -> main 1: the side commit between them is skipped
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), m1);
    ctx->KeyPress(ImGuiKey_UpArrow); // and back
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), m2);
    GG_CHECK(selectedCommits(s) == std::set<std::string>{m2});
    ctx->KeyPress(ImGuiMod_Alt | ImGuiKey_DownArrow); // the next row in list order
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), s2);
    ctx->KeyPress(ImGuiMod_Alt | ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), m2);
    // The side path: side 2 -> side 1 -> the commit it branched from.
    clickRow(s, s2);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), s1);
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), s2);
    // The end of a path: the root has no parent.
    clickRow(s, root);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(selected(), root);
    // Shift+arrow still extends by row order.
    clickRow(s, m2);
    ctx->KeyPress(ImGuiMod_Shift | ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK((selectedCommits(s) == std::set<std::string>{m2, s2}));
}

GG_TEST("history", "stepTarget gives the same targets and scans only for a changed selection")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string merge = interleavedLanes(s, repo);
    const std::string m2 = s.revParse(repo, "main^");
    const std::string m1 = s.revParse(repo, "main^^");
    const std::string s2 = s.revParse(repo, "side");
    const std::string s1 = s.revParse(repo, "side^");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(merge));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(m2).c_str()); }));
    auto& h = s.session()->history();
    const auto visible = [&](const std::string& hex) {
        const auto ids = h.visibleIds();
        for (size_t i = 0; i < ids.size(); ++i)
            if (ids[i].hex() == hex)
                return static_cast<int>(i);
        return -1;
    };
    clickRow(s, m2);
    struct Case { int dir; bool rowOrder; std::string want; };
    const Case table[] = {{+1, false, m1}, {-1, false, merge}, {+1, true, s2}, {-1, true, merge}};
    for (const Case& c : table) {
        int pos = -1;
        GG_CHECK(h.stepTarget(c.dir, c.rowOrder, pos) == visible(c.want));
        GG_CHECK(pos == visible(m2));
    }
    // Idle frames call stepTarget (the key routing) but never scan: the answers come from the cache.
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    clickRow(s, s2);
    ctx->Yield(3);
    const int calls = h.stepCalls();
    const int scans = h.stepScans();
    ctx->Yield(20);
    GG_CHECK(h.stepCalls() > calls);
    GG_CHECK(h.stepScans() == scans);
    // A selection change scans at most once for each query; the keys still work.
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(3);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s1);
    GG_CHECK(h.stepScans() - scans <= 4);
    const int after = h.stepScans();
    ctx->Yield(20);
    GG_CHECK(h.stepScans() == after);
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s2);
    // A list change with the same selection drops the cache: the filter drops the merge row from the visible list.
    const int before = h.stepScans();
    ctx->ItemInputValue("//History/##hist_filter", "-Merge");
    GG_CHECK(s.waitUntil([&] { return visible(merge) < 0 && visible(s1) >= 0; }));
    ctx->Yield(3);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s2);
    int pos = -1;
    GG_CHECK(h.stepTarget(+1, false, pos) == visible(s1));
    GG_CHECK(pos == visible(s2));
    GG_CHECK(h.stepTarget(+1, true, pos) == visible(s2) + 1);
    GG_CHECK(h.stepScans() > before);
    ctx->ItemInputValue("//History/##hist_filter", "");
}

GG_TEST("history", "Alt+Up at the top commit moves the nav cursor to the Working tree row")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    ImGuiContext& g = *ImGui::GetCurrentContext();
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    clickRow(s, s.head(repo));
    ctx->KeyDown(ImGuiMod_Alt); // Alt goes down a frame earlier, as with a hand: the menu layer stays off
    ctx->Yield(2);
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    ctx->KeyUp(ImGuiMod_Alt);
    ctx->Yield(2);
    GG_CHECK(s.session()->selection().kind == ggui::SelKind::WorkingTree);
    GG_CHECK(g.NavId == ctx->ItemInfo("//History/**/###row_wt").ID);
}

GG_TEST("history", "Up prefers the child on the same lane")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string merge = interleavedLanes(s, repo);
    const std::string base = s.revParse(repo, "side~2");
    const std::string m1 = s.revParse(repo, "main~2");
    const std::string s1 = s.revParse(repo, "side^");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(merge));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(base).c_str()); }));
    const auto& rows = s.session()->history().rows();
    const auto laneOf = [&](const std::string& hex) {
        for (const auto& r : rows)
            if (r.id.hex() == hex)
                return r.lane;
        return -1;
    };
    // Precondition: both children have the base as first parent; only the main one shares its lane.
    GG_REQUIRE(laneOf(m1) == laneOf(base) && laneOf(s1) != laneOf(base));
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    clickRow(s, base);
    ctx->KeyPress(ImGuiKey_UpArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), m1);
}

GG_TEST("history", "Down goes to the first parent of a merge")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    s.git(repo, {"switch", "-q", "-c", "side"});
    s.commitFile(repo, "s1.txt", "s1", "side 1");
    s.git(repo, {"switch", "-q", "main"});
    s.commitFile(repo, "m1.txt", "m1", "main 1");
    s.git(repo, {"switch", "-q", "side"});
    s.commitFile(repo, "s2.txt", "s2", "side 2");
    s.git(repo, {"merge", "-q", "--no-ff", "-m", "Merge main", "main"});
    const std::string merge = s.head(repo);
    const std::string first = s.revParse(repo, "HEAD^1");
    const std::string second = s.revParse(repo, "HEAD^2");
    GG_REQUIRE(first != second);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(merge));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(first).c_str()) && s.itemExists(rowRef(second).c_str()); }));
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    clickRow(s, merge);
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), first);
}

GG_TEST("history", "arrows move row by row in a filtered list")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string merge = interleavedLanes(s, repo);
    const std::string s2 = s.revParse(repo, "side");
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(merge));
    auto& history = s.session()->history();
    ctx->ItemInputValue("//History/##hist_filter", "side");
    GG_REQUIRE(s.waitUntil([&] { return !history.graphShown() && history.visibleIds().size() == 3; }));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(merge).c_str()) && s.itemExists(rowRef(s2).c_str()); }));
    ctx->SetInputMode(ImGuiInputSource_Keyboard);
    clickRow(s, merge); // its first parent is hidden by the filter: the next row is taken
    ctx->KeyPress(ImGuiKey_DownArrow);
    ctx->Yield(2);
    GG_CHECK_STR_EQ(s.session()->selection().id.hex(), s2);
}

// hideNewRefs: which refs of `now` that `before` lacks the panel hides. Refs are "b:name", "r:remote/name",
// "t:name" and "k:<one hex char>".
GG_TEST("history", "hideNewRefs: table of settings, groups, categories, tags, kept and the checked-out branch")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    GG_REQUIRE(s.openRepository(repo));
    auto& history = s.session()->history();
    auto& settings = s.session()->app().settings().data();
    const auto full = [](const std::string& r) {
        const std::string n = r.substr(2);
        switch (r[0]) {
        case 'b': return "refs/heads/" + n;
        case 'r': return "refs/remotes/" + n;
        case 't': return "refs/tags/" + n;
        default: return gg::keep::refName(std::string(40, n[0]));
        }
    };
    const auto snap = [](const std::vector<std::string>& refs, bool detached) {
        ggui::core::Snapshot sn;
        sn.headBranch = "main";
        sn.headDetached = detached;
        for (const auto& r : refs) {
            const std::string n = r.substr(2);
            if (r[0] == 'b') {
                sn.branches.push_back({});
                sn.branches.back().name = n;
            } else if (r[0] == 'r') {
                sn.remoteBranches.push_back({});
                sn.remoteBranches.back().remote = n.substr(0, n.find('/'));
                sn.remoteBranches.back().name = n;
            } else if (r[0] == 't') {
                sn.tags.push_back({});
                sn.tags.back().name = n;
            } else {
                sn.kept.push_back({});
                sn.kept.back().id = Oid::fromHex(std::string(40, n[0]));
            }
        }
        return sn;
    };
    struct Row {
        const char* name;
        bool hideBranches, hideTags, detached;
        std::vector<std::string> hidden, before, now, expect; // `expect`: the refs newly hidden
    };
    const std::vector<Row> rows = {
        {"empty snapshots", true, true, false, {}, {}, {}, {}},
        {"no change", true, true, false, {}, {"b:a", "t:v1"}, {"b:a", "t:v1"}, {}},
        {"setting off: a new branch stays shown", false, false, false, {}, {"b:a"}, {"b:a", "b:topic"}, {}},
        {"setting on: a new branch is hidden, an old one is not", true, false, false, {}, {"b:a"}, {"b:a", "b:topic"}, {"b:topic"}},
        {"setting on: the checked-out branch stays shown", true, false, false, {}, {"b:a"}, {"b:a", "b:main"}, {}},
        {"detached HEAD: a branch of the HEAD name is hidden", true, false, true, {}, {"b:a"}, {"b:a", "b:main"}, {"b:main"}},
        {"setting on: a kept commit is not hidden", true, false, false, {}, {"b:a"}, {"b:a", "k:1"}, {}},
        {"category all hidden: a new branch is hidden", false, false, false, {"b:a"}, {"b:a"}, {"b:a", "b:topic"}, {"b:topic"}},
        {"category partly shown: a new branch is shown", false, false, false, {"b:a"}, {"b:a", "b:c"}, {"b:a", "b:c", "b:topic"}, {}},
        {"folder all hidden: a new branch in it is hidden", false, false, false, {"b:f/x", "b:f/y"}, {"b:f/x", "b:f/y", "b:z"},
            {"b:f/x", "b:f/y", "b:z", "b:f/new", "b:f/g/deep", "b:other"}, {"b:f/new", "b:f/g/deep"}},
        {"folder partly shown: a new branch in it is shown", false, false, false, {"b:f/x"}, {"b:f/x", "b:f/y"},
            {"b:f/x", "b:f/y", "b:f/new"}, {}},
        {"remote with all hidden: its new branch is hidden, another remote is not", false, false, false, {"r:origin/m"},
            {"r:origin/m"}, {"r:origin/m", "r:origin/n", "r:up/n"}, {"r:origin/n"}},
        {"kept all hidden: a new kept commit is hidden", false, false, false, {"k:1"}, {"k:1"}, {"k:1", "k:2"}, {"k:2"}},
        {"tags: setting on hides a new tag only", false, true, false, {}, {"t:v1"}, {"t:v1", "t:v2"}, {"t:v2"}},
        {"tags: setting off", false, false, false, {}, {"t:v1"}, {"t:v1", "t:v2"}, {}},
        {"branches and tags together", true, true, false, {}, {}, {"b:n", "t:n"}, {"b:n", "t:n"}},
    };
    for (const auto& row : rows) {
        ctx->LogInfo("row: %s", row.name);
        history.showAllRefs();
        settings.branchesHideNew = row.hideBranches;
        settings.tagsHideNew = row.hideTags;
        std::vector<std::string> names;
        for (const auto& h : row.hidden)
            names.push_back(full(h));
        history.setRefsVisible(names, false);
        const bool hid = history.hideNewRefs(snap(row.before, row.detached), snap(row.now, row.detached));
        GG_CHECK_EQ(hid, !row.expect.empty());
        std::set<std::string> want(names.begin(), names.end());
        for (const auto& e : row.expect)
            want.insert(full(e));
        std::set<std::string> all;
        for (const auto* list : {&row.before, &row.now, &row.hidden})
            for (const auto& r : *list)
                all.insert(full(r));
        for (const auto& name : all)
            GG_CHECK_EQ(history.refStoredVisible(name), !want.count(name));
    }
    settings.branchesHideNew = false;
    settings.tagsHideNew = false;
}

// planDrop: the plan for a drop of `source` on a zone of `target`, by the modifiers.
GG_TEST("history", "planDrop: table of zones, modifiers, neighbours, root and unknown commits")
{
    using Panel = ggui::HistoryPanel;
    const fs::path repo = s.fixture(Recipe::Linear);
    std::string c[5];
    for (int i = 0; i < 5; ++i)
        c[i] = s.revParse(repo, "HEAD~" + std::to_string(i));
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.itemExists(rowRef(c[4]).c_str()); }));
    auto& history = s.session()->history();
    const auto at = [&](const std::string& hex) {
        const auto vis = history.visibleIndexes();
        for (size_t i = 0; i < vis.size(); ++i)
            if (history.rows()[static_cast<size_t>(vis[i])].id.hex() == hex)
                return static_cast<int>(i);
        return -1;
    };
    const auto sh = [&](int i) { return c[i].substr(0, 7); };
    enum { Ctrl = 1, Shift = 2 };
    using Z = Panel::DropZone;
    using A = Panel::DropAct;
    struct Row {
        const char* name;
        bool free;
        int source, target; // index in c; 9 = an unknown commit as the source
        Z zone;
        int mods;
        A act;
        std::string hint; // "" = not checked
    };
    const std::vector<Row> rows = {
        {"busy", false, 0, 2, Z::Middle, 0, A::Busy, "Wait: another task runs"},
        {"onto itself", true, 2, 2, Z::Middle, Ctrl, A::None, ""},
        {"top zone onto itself", true, 2, 2, Z::Top, 0, A::None, ""},
        {"top gap next to the dragged row (it is above)", true, 0, 1, Z::Top, 0, A::None, ""},
        {"bottom gap next to the dragged row (it is below)", true, 1, 0, Z::Bottom, 0, A::None, ""},
        {"unknown source", true, 9, 2, Z::Middle, 0, A::None, ""},
        {"top: between a child and its parent", true, 0, 2, Z::Top, 0, A::ReorderAbove, "Move between " + sh(1) + " and " + sh(2)},
        {"top: above the first row is a new tip", true, 3, 0, Z::Top, 0, A::ReorderAbove, "Move above " + sh(0) + " (new tip)"},
        {"bottom: between a child and its parent", true, 0, 2, Z::Bottom, 0, A::ReorderBelow, "Move between " + sh(2) + " and " + sh(3)},
        {"bottom: below the root has no neighbour", true, 0, 4, Z::Bottom, 0, A::ReorderBelow, "Move below " + sh(4)},
        {"middle, no modifier: the chooser", true, 0, 3, Z::Middle, 0, A::Chooser, ""},
        {"middle, Ctrl: squash into an ancestor", true, 0, 3, Z::Middle, Ctrl, A::Squash, "Squash into " + sh(3)},
        {"squash into the direct parent", true, 1, 2, Z::Middle, Ctrl, A::Squash, "Squash into " + sh(2)},
        {"squash onto a descendant is refused", true, 3, 0, Z::Middle, Ctrl, A::None, ""},
        {"squash of the root (no parent) is refused", true, 4, 1, Z::Middle, Ctrl, A::None, ""},
        {"middle, Shift: move after", true, 0, 3, Z::Middle, Shift, A::MoveAfter, "Move after " + sh(3)},
        {"middle, Ctrl+Shift: move before", true, 0, 3, Z::Middle, Ctrl | Shift, A::MoveBefore, "Move before " + sh(3)},
        {"move of the root is allowed on a linear history", true, 4, 1, Z::Middle, Shift, A::MoveAfter, "Move after " + sh(1)},
        {"move onto a descendant is allowed on a linear history", true, 3, 0, Z::Middle, Shift, A::MoveAfter, "Move after " + sh(0)},
    };
    ImGuiIO& io = ImGui::GetIO();
    for (const auto& row : rows) {
        ctx->LogInfo("row: %s", row.name);
        const Oid source = row.source == 9 ? Oid::fromHex(std::string(40, 'e')) : Oid::fromHex(c[row.source]);
        const int index = at(c[row.target]);
        GG_REQUIRE(index >= 0);
        const auto* target = history.row(Oid::fromHex(c[row.target]));
        GG_REQUIRE(target);
        io.KeyCtrl = (row.mods & Ctrl) != 0;
        io.KeyShift = (row.mods & Shift) != 0;
        io.KeyAlt = false;
        const auto plan = history.planDrop(row.free, source, *target, index, row.zone);
        io.KeyCtrl = io.KeyShift = false;
        GG_CHECK(plan.act == row.act);
        if (!row.hint.empty())
            GG_CHECK_STR_EQ(plan.hint, row.hint);
    }
}

// squashCommits: the commits that Squash folds for a selection shape.
GG_TEST("history", "squashCommits: table of empty, single, range, gap, merge, root and unknown selections")
{
    const fs::path repo = s.fixture(Recipe::Merges);
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.expandMerge(s.revParse(repo, "main")));
    const auto& history = s.session()->history();
    // The rows are newest first. Find a merge, a commit with a plain parent, and the root.
    const ggui::core::HistoryRow *merge = nullptr, *plain = nullptr, *root = nullptr;
    for (const auto& r : history.rows()) {
        if (r.parents.size() > 1 && !merge)
            merge = &r;
        if (r.parents.empty())
            root = &r;
        const auto* p = r.parents.size() == 1 ? history.row(r.parents.front()) : nullptr;
        if (!plain && p && p->parents.size() == 1)
            plain = &r;
    }
    GG_REQUIRE(merge && plain && root);
    const Oid parent = plain->parents.front();
    const Oid grandparent = history.row(parent)->parents.front();
    struct Row {
        const char* name;
        std::vector<Oid> ids;
        bool contiguous;
        std::vector<Oid> expect;
        const char* why; // the refusal text, nullptr when the squash is allowed
    };
    const Oid unknown = Oid::fromHex(std::string(40, 'e'));
    const std::vector<Row> table = {
        {"empty selection", {}, false, {}, "Select one commit, or adjacent commits (no gaps)."},
        {"single commit: it and its parent", {plain->id}, false, {plain->id, parent}, nullptr},
        {"single commit marked contiguous", {plain->id}, true, {plain->id, parent}, nullptr},
        {"adjacent range: exactly those", {plain->id, parent}, true, {plain->id, parent}, nullptr},
        {"two commits with a gap", {plain->id, grandparent}, false, {}, "Select one commit, or adjacent commits (no gaps)."},
        {"single merge", {merge->id}, false, {}, "A merge commit cannot be squashed."},
        {"range that holds a merge", {merge->id, plain->id}, true, {}, "A merge commit cannot be squashed."},
        {"single root: no parent", {root->id}, false, {}, "A root commit has no parent to squash into."},
        {"unknown commit", {unknown}, false, {}, "A merge commit cannot be squashed."},
        {"range that holds an unknown commit", {plain->id, unknown}, true, {}, "A merge commit cannot be squashed."},
    };
    for (const auto& row : table) {
        ctx->LogInfo("row: %s", row.name);
        ggui::SelectionShape sel;
        sel.ids = row.ids;
        sel.contiguous = row.contiguous;
        const char* why = "unset";
        const auto out = ggui::squashCommits(*s.session(), sel, &why);
        GG_CHECK(out == row.expect);
        GG_CHECK_EQ(why == nullptr, row.why == nullptr);
        if (row.why && why)
            GG_CHECK_STR_EQ(why, row.why);
    }
}

GG_TEST("history", "a reveal keeps Show more, and a commit that no ref reaches costs no walk")
{
    const fs::path repo = s.fixture(Recipe::Linear);
    const std::string orphan = s.gitOut(repo, {"commit-tree", "-m", "Orphan", "HEAD^{tree}"});
    GG_REQUIRE(s.openRepository(repo));
    GG_REQUIRE(s.waitUntil([&] { return s.session()->snapshot() != nullptr; }));
    const RevealRun lost = revealCore(s, repo, orphan);
    GG_CHECK(!lost.result.found);
    GG_CHECK(!lost.complete);

    const auto handle = gg::git2::openRepository(repo);
    ggui::core::HistoryState state;
    std::shared_ptr<ggui::core::HistoryBatch> last;
    const auto emit = [&](std::shared_ptr<ggui::core::HistoryBatch> b) { last = std::move(b); };
    ggui::core::historyStart(handle.get(), state, 1, ggui::core::HistoryScope{}, s.session()->snapshot(), 1,
        gg::CancelToken::none(), emit);
    const auto target = Oid::fromHex(s.revParse(repo, "HEAD~2"));
    GG_CHECK(ggui::core::historyReveal(handle.get(), state, target, gg::CancelToken::none(), emit).found);
    GG_REQUIRE(last && !state.complete);
    GG_CHECK(last->truncated);
}

} // namespace ggtest
