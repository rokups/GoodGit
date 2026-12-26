#include "util/Ui.hpp"
#include "util/Frames.hpp"

#include "shell/Theme.hpp"
#include "shell/Widgets.hpp"

#include <libgg/GitRunner.hpp>

#include <IconsMaterialSymbols.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace ggui {

std::string modeText(std::uint32_t mode)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%06o", mode);
    return buf;
}

std::string remoteHost(const std::string& url)
{
    std::string authority;
    const size_t scheme = url.find("://");
    if (scheme != std::string::npos) {
        if (url.compare(0, scheme, "file") == 0)
            return {};
        const size_t start = scheme + 3;
        authority = url.substr(start, std::min(url.find_first_of("/?#", start), url.size()) - start);
        if (const size_t at = authority.rfind('@'); at != std::string::npos)
            authority.erase(0, at + 1);
        // Port: after the last ':' unless inside an IPv6 literal's brackets.
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos && (authority.empty() || authority.back() != ']'))
            authority.erase(colon);
        return authority;
    }
    // scp-like "[user@]host:path": a colon before any slash, and more than a drive letter before it.
    const size_t colon = url.find(':');
    if (colon == std::string::npos || colon < 2 || url.find('/') < colon)
        return {};
    authority = url.substr(0, colon);
    if (const size_t at = authority.rfind('@'); at != std::string::npos)
        authority.erase(0, at + 1);
    return authority;
}

void sameLineIfFits(float nextWidth)
{
    ImGui::SameLine();
    if (ImGui::GetContentRegionAvail().x < nextWidth)
        ImGui::NewLine();
}

float checkboxWidth(const char* label)
{
    const float text = ImGui::CalcTextSize(label, nullptr, true).x;
    return ImGui::GetFrameHeight() + (text > 0.0f ? ImGui::GetStyle().ItemInnerSpacing.x + text : 0.0f);
}

float comboWidth(std::initializer_list<const char*> options)
{
    float widest = 0.0f;
    for (const char* option : options)
        widest = std::max(widest, ImGui::CalcTextSize(option).x);
    return widest + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetFrameHeight();
}

float labelledWidth(float fieldWidth, const char* label)
{
    const float text = ImGui::CalcTextSize(label, nullptr, true).x;
    return fieldWidth + (text > 0.0f ? ImGui::GetStyle().ItemInnerSpacing.x + text : 0.0f);
}

std::string trackedName(const std::string& branch, const std::string& upstream, const std::string& remote)
{
    if (upstream.rfind("refs/heads/", 0) == 0)
        return upstream.substr(11);
    if (remote.empty() || upstream.compare(0, remote.size(), remote) != 0 || upstream.size() == remote.size())
        return upstream;
    if (upstream.compare(remote.size() + 1, std::string::npos, branch) == 0)
        return remote;
    return upstream;
}

std::string summaryText(const core::RepoSummary& s, int elidePrefix, int elideSuffix)
{
    switch (s.health) {
    case core::RepoSummary::Health::Ok: break;
    case core::RepoSummary::Health::Missing: return "missing";
    case core::RepoSummary::Health::NotRepo: return "not a repository";
    case core::RepoSummary::Health::Unreadable: return "unreadable";
    }
    const auto shorten = [&](const std::string& name) { return elidePrefix > 0 ? elideMiddle(name, elidePrefix, elideSuffix) : name; };
    std::string text = s.detached ? std::string("detached") : shorten(s.branch);
    if (!s.upstream.empty()) {
        text += "@" + shorten(trackedName(s.branch, s.upstream, s.upstreamRemote));
        if (s.ahead)
            text += " " ICON_MS_ARROW_UPWARD_ALT + core::countText(s.ahead);
        if (s.behind)
            text += " " ICON_MS_ARROW_DOWNWARD_ALT + core::countText(s.behind);
    }
    return text;
}

bool summaryWarns(const core::RepoSummary& s)
{
    return s.health != core::RepoSummary::Health::Ok;
}

std::string summaryWarningText(const core::RepoSummary& s)
{
    switch (s.health) {
    case core::RepoSummary::Health::Ok: break;
    case core::RepoSummary::Health::Missing: return "The path does not exist.";
    case core::RepoSummary::Health::NotRepo: return "The path is not a Git repository.";
    case core::RepoSummary::Health::Unreadable: return "The path cannot be read.";
    }
    return {};
}

std::string summaryWarnPrefix(const core::RepoSummary* s)
{
    return warnIconPrefix(s && summaryWarns(*s));
}

std::string warnIconPrefix(bool warns)
{
    return warns ? std::string(ICON_MS_WARNING " ") : std::string();
}

ImU32 withAlpha(ImU32 color, int alpha) { return (color & ~IM_COL32_A_MASK) | (static_cast<ImU32>(alpha) << IM_COL32_A_SHIFT); }

ImU32 summaryWarnColor()
{
    return theme().palette().warning;
}

int unavailableRepoCount(const std::vector<core::RepoSummary>& recent, const std::vector<core::RepoSummary>& listed)
{
    std::set<std::filesystem::path> seen;
    int count = 0;
    for (const auto* infos : {&recent, &listed})
        for (const auto& info : *infos)
            if (seen.insert(info.path).second && summaryWarns(info))
                ++count;
    return count;
}

std::string summaryNamesText(const core::RepoSummary& s)
{
    std::string text;
    if (!s.detached)
        text += "\nBranch: " + s.branch;
    if (!s.upstream.empty())
        text += "\nUpstream: " + s.upstream;
    return text;
}

void disabledMenuItem(const char* icon, const char* label, const char* reason, const char* shortcut)
{
    ImGui::MenuItemEx(label, icon, shortcut, false, false);
    if (reason && itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
        tooltip("%s", reason);
}

void drawBadge(const char* label, ImU32 color, bool outlined, size_t dimFrom)
{
    const char* end = ImGui::FindRenderedTextEnd(label);
    const ImVec2 textSize = ImGui::CalcTextSize(label, end);
    // The item is exactly one text line tall so the badge keeps the line's baseline and height
    // (history rows have a fixed pitch); the pill is drawn slightly outside it, into the padding.
    const float padX = ImGui::GetFontSize() * 0.3f;
    const float padY = 1.0f;
    const ImVec2 size(textSize.x + padX * 2, textSize.y);
    // Sits on the line's text baseline (next to framed widgets the text is lower by the frame
    // padding: CurrLineTextBaseOffset).
    const float baseline = ImGui::GetCurrentWindow()->DC.CurrLineTextBaseOffset;
    const ImVec2 cursor = ImGui::GetCursorScreenPos();
    const ImVec2 pos(cursor.x, cursor.y + baseline);
    // A registered item (tests and tooltips find it) that does not take hover or clicks: those
    // belong to what the badge sits on (a history row, the toolbar).
    ImGui::ItemSize(ImVec2(size.x, size.y + baseline), baseline);
    const ImGuiID id = ImGui::GetID(label);
    ImGui::ItemAdd(ImRect(pos, ImVec2(pos.x + size.x, pos.y + size.y)), id);
    [[maybe_unused]] ImGuiContext& g = *ImGui::GetCurrentContext(); // used by the test-engine hook
    IMGUI_TEST_ENGINE_ITEM_INFO(id, label, ImGuiItemStatusFlags_None);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float rounding = ImGui::GetFontSize() * 0.25f;
    const ImVec2 a(pos.x, pos.y - padY), b(pos.x + size.x, pos.y + size.y + padY);
    dl->AddRectFilled(a, b, color, rounding);
    if (outlined)
        dl->AddRect(a, b, theme().palette().badgeOutline, rounding, 0, 1.5f);
    const ImU32 textColor = theme().palette().badgeText;
    const char* split = dimFrom < static_cast<size_t>(end - label) ? label + dimFrom : end;
    dl->AddText(ImVec2(pos.x + padX, pos.y), textColor, label, split);
    if (split != end) {
        // The rest (a pill's "@remote" parts) is the same color at 60% alpha.
        const ImU32 alpha = static_cast<ImU32>(static_cast<float>((textColor >> IM_COL32_A_SHIFT) & 0xFF) * 0.6f);
        const ImU32 dimmed = (textColor & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
        dl->AddText(ImVec2(pos.x + padX + ImGui::CalcTextSize(label, split).x, pos.y), dimmed, split, end);
    }
}

namespace {

// Where a press landed on a clickable text item.
enum class Hit { None, Lead, Rest };

// Text with bytes from `dimFrom` on dimmed. With `clickable` the item takes clicks (hand cursor, no
// highlight) and reports a press on the part before the split (Lead) or after it (Rest).
Hit textItem(const char* label, const char* end, size_t dimFrom, ImGuiID id, bool clickable = false, [[maybe_unused]] const char* infoLabel = nullptr)
{
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    if (window->SkipItems)
        return Hit::None;
    const ImVec2 size = ImGui::CalcTextSize(label, end);
    const ImVec2 pos(window->DC.CursorPos.x, window->DC.CursorPos.y + window->DC.CurrLineTextBaseOffset);
    const ImRect bb(pos, ImVec2(pos.x + size.x, pos.y + size.y));
    ImGui::ItemSize(size, 0.0f);
    if (!ImGui::ItemAdd(bb, id))
        return Hit::None;
    const char* split = label + std::min(dimFrom, static_cast<size_t>(end - label));
    const float splitX = pos.x + ImGui::CalcTextSize(label, split).x;
    Hit hit = Hit::None;
    if (id != 0) {
        [[maybe_unused]] ImGuiContext& g = *ImGui::GetCurrentContext(); // used by the test-engine hook
        if (clickable) {
            bool hovered = false, held = false;
            if (ImGui::ButtonBehavior(bb, id, &hovered, &held))
                hit = hovered && ImGui::GetIO().MousePos.x < splitX ? Hit::Lead : Hit::Rest;
            if (hovered)
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        } else {
            // Hover is tracked (tooltips, context menus, the test engine) but never drawn.
            // (ImGui::SetNextItemAllowOverlap() lets a button drawn on top of the text be hovered.)
            ImGui::ItemHoverable(bb, id, ImGui::GetCurrentContext()->LastItemData.ItemFlags & ImGuiItemFlags_AllowOverlap);
        }
        IMGUI_TEST_ENGINE_ITEM_INFO(id, infoLabel ? infoLabel : label, ImGuiItemStatusFlags_None);
    }
    ImDrawList* dl = window->DrawList;
    dl->AddText(pos, ImGui::GetColorU32(ImGuiCol_Text), label, split);
    if (split < end)
        dl->AddText(ImVec2(splitX, pos.y), ImGui::GetColorU32(ImGuiCol_TextDisabled), split, end);
    return hit;
}

// The X range of the highlighted prefix of the ID drawn last (see lastIdPrefixRange).
ImVec2 g_lastIdPrefixRange;

// The first `shownLen` characters of `hex`, split after `lead`. A click on the lead part copies the short ID
// (the first kShortIdLength characters), a click on the rest copies all of `hex`.
void idItem(const std::string& hex, size_t shownLen, size_t lead, const char* id, bool clickable)
{
    // The buffers are reused: this runs for every visible ID, every frame.
    thread_local std::string shown, label;
    shown.assign(hex, 0, shownLen);
    label = shown;
    if (id) {
        label += "###";
        label += id;
    }
    const float left = ImGui::GetCurrentWindow()->DC.CursorPos.x;
    g_lastIdPrefixRange = ImVec2(left, left + ImGui::CalcTextSize(shown.c_str(), shown.c_str() + std::min(lead, shown.size())).x);
    const Hit hit = textItem(label.c_str(), label.c_str() + shown.size(), lead, id ? ImGui::GetID(label.c_str()) : 0,
        clickable && id);
    if (hit != Hit::None)
        ImGui::SetClipboardText((hit == Hit::Lead ? hex.substr(0, kShortIdLength) : hex).c_str());
}

} // namespace

void plainText(const char* label)
{
    const char* end = ImGui::FindRenderedTextEnd(label);
    textItem(label, end, std::string::npos, *end ? ImGui::GetID(label) : 0);
}

void plainText(const std::string& text, const std::string& id)
{
    const std::string idLabel = "###" + id;
    // The test engine shows the item under "text###id", as for plainText(const char*).
    const std::string info = text + idLabel;
    textItem(text.c_str(), text.c_str() + text.size(), std::string::npos, ImGui::GetID(idLabel.c_str()), false, info.c_str());
}

// A short commit ID: the first kShortIdLength characters of `hex`, split after kIdPrefixLength. Registered like
// plainText under `id` when given. With `clickable` (needs an id) a click on the highlighted prefix copies the
// short ID and a click on the dimmed rest copies the full `hex`; the hand cursor shows on hover.
static void shortIdText(const std::string& hex, const char* id = nullptr, bool clickable = false)
{
    idItem(hex, kShortIdLength, kIdPrefixLength, id, clickable);
}

// A full commit ID: split after kShortIdLength. Clickable like shortIdText (the prefix copies the short ID).
static void fullIdText(const std::string& hex, const char* id = nullptr, bool clickable = false)
{
    idItem(hex, std::string::npos, kShortIdLength, id, clickable);
}

// The X range [min, max) on screen of the highlighted prefix of the ID that shortIdText / fullIdText drew last.
static ImVec2 lastIdPrefixRange() { return g_lastIdPrefixRange; }

// Tooltip text wraps at this many font sizes and is cut after this many wrapped lines.
static float tooltipWrapWidth() { return ImGui::GetFontSize() * 40.0f; }
static constexpr int kTooltipMaxLines = 10;

void tooltipText(std::string_view text)
{
    if (text.empty())
        return;
    const float wrap = tooltipWrapWidth();
    const char* const begin = text.data();
    const char* const end = begin + text.size();
    // Walk the lines the way ImGui's wrapped text rendering breaks them (the explicit '\n' ends a line too).
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize();
    const char* line = begin;
    const char* cut = nullptr;
    for (int i = 0; i < kTooltipMaxLines && line < end; ++i) {
        const char* eol = font->CalcWordWrapPosition(size, line, end, wrap);
        const char* next = ImTextCalcWordWrapNextLineStart(eol, end);
        if (i == kTooltipMaxLines - 1 && next < end) {
            // The last line shown also holds the ellipsis: wrap it narrower so the ellipsis fits.
            static const char* const ellipsis = "\xE2\x80\xA6";
            eol = font->CalcWordWrapPosition(size, line, end, wrap - ImGui::CalcTextSize(ellipsis).x);
            while (eol > line && ImCharIsBlankA(eol[-1]))
                --eol;
            cut = eol;
        }
        line = next;
    }
    ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + wrap);
    if (cut) {
        const std::string shown = std::string(begin, cut) + "\xE2\x80\xA6";
        ImGui::TextUnformatted(shown.c_str(), shown.c_str() + shown.size());
    } else {
        ImGui::TextUnformatted(begin, end);
    }
    ImGui::PopTextWrapPos();
}

namespace {

struct ScrollRecord {
    float scrollX = 0.0f;
    float scrollY = 0.0f;
    double changedAt = -1.0e9; // ImGui time of the last change of the scroll position
    int frame = 0;             // the last frame the record was updated in
};
std::unordered_map<ImGuiID, ScrollRecord> g_scrollRecords;
constexpr int kScrollRecordMaxAge = 60; // frames a record may go without an update
constexpr int kScrollPrunePeriod = 30;  // frames between two prunes

// Compares the window's scroll position with the record; a window not seen in the last frame only gets a baseline.
ScrollRecord& updateScrollRecord(const ImGuiWindow* w, int frame, double now)
{
    auto [it, fresh] = g_scrollRecords.try_emplace(w->ID);
    ScrollRecord& r = it->second;
    if (!fresh && r.frame >= frame - 1
        && (std::abs(w->Scroll.x - r.scrollX) > 0.5f || std::abs(w->Scroll.y - r.scrollY) > 0.5f))
        r.changedAt = now;
    r.scrollX = w->Scroll.x;
    r.scrollY = w->Scroll.y;
    r.frame = frame;
    return r;
}

} // namespace

void trackScrolling()
{
    // Every window every frame, not only those that ask: a tooltip site is reached only once its hover delay has
    // passed, and a record that old would take the scrolled position as its baseline.
    const int frame = ImGui::GetFrameCount();
    const double now = ImGui::GetTime();
    for (const ImGuiWindow* w : ImGui::GetCurrentContext()->Windows)
        if (w->Active)
            updateScrollRecord(w, frame, now);
    // Windows that are gone leave their record behind: drop the ones not updated for a while.
    if (frame % kScrollPrunePeriod == 0)
        std::erase_if(g_scrollRecords, [&](const auto& e) { return frame - e.second.frame > kScrollRecordMaxAge; });
}

size_t scrollRecordCount() { return g_scrollRecords.size(); }

bool listScrolling()
{
    const int frame = ImGui::GetFrameCount();
    const double now = ImGui::GetTime();
    bool scrolling = false;
    // The window and the windows it is a child of: a tooltip over a table's rows asks from inside its scroll child.
    for (ImGuiWindow* w = ImGui::GetCurrentWindowRead(); w; w = w->ParentWindow) {
        scrolling = scrolling || now - updateScrollRecord(w, frame, now).changedAt < kScrollSettleSeconds;
        if (!(w->Flags & ImGuiWindowFlags_ChildWindow))
            break;
    }
    // The settle time ends without input: ask for frames until it is over.
    if (scrolling)
        requestAnimation();
    return scrolling;
}

bool tooltipAllowed() { return !listScrolling(); }

bool itemHoveredForTooltip(ImGuiHoveredFlags extra) { return ImGui::IsItemHovered(extra | ImGuiHoveredFlags_DelayNormal); }

bool beginTooltip() { return tooltipAllowed() && ImGui::BeginTooltip(); }

namespace {
struct TooltipTextCache {
    ImGuiID key = 0;
    uint64_t revision = 0;
    int lastFrame = -2;
    std::string text;
};
TooltipTextCache g_tooltipText; // one entry: only one tooltip is visible at a time
int g_tooltipTextBuilds = 0;
} // namespace

const std::string& cachedTooltipText(ImGuiID key, uint64_t revision, const std::function<std::string()>& build)
{
    const int frame = ImGui::GetFrameCount();
    TooltipTextCache& c = g_tooltipText;
    // Asked for in the previous frame (or this one) too: the tooltip has stayed shown.
    if (c.key != key || c.revision != revision || c.lastFrame < frame - 1) {
        ++g_tooltipTextBuilds;
        c.text = build();
        c.key = key;
        c.revision = revision;
    }
    c.lastFrame = frame;
    return c.text;
}

int tooltipTextBuilds() { return g_tooltipTextBuilds; }

void tooltip(const char* fmt, ...)
{
    if (!tooltipAllowed())
        return;
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    const int n = std::vsnprintf(nullptr, 0, fmt, copy);
    va_end(copy);
    std::string text(n > 0 ? static_cast<size_t>(n) : 0, '\0');
    if (n > 0)
        std::vsnprintf(text.data(), text.size() + 1, fmt, args);
    va_end(args);
    // As SetTooltip does: a tooltip submitted earlier in the frame is replaced, not appended to.
    if (!ImGui::BeginTooltipEx(ImGuiTooltipFlags_OverridePrevious, ImGuiWindowFlags_None))
        return;
    tooltipText(text);
    ImGui::EndTooltip();
}

void idTooltip(const std::string& hex, const std::string& rest, const std::function<void()>& extra)
{
    if (!beginTooltip())
        return;
    fullIdText(hex);
    if (!rest.empty())
        tooltipText(rest);
    if (extra)
        extra();
    ImGui::EndTooltip();
}

void badgeSameLineIfFits(const char* label)
{
    const char* end = ImGui::FindRenderedTextEnd(label);
    // The width drawBadge gives the item: the text and a padding on each side.
    const float width = ImGui::CalcTextSize(label, end).x + ImGui::GetFontSize() * 0.6f;
    const float lineStart = ImGui::GetWindowPos().x + ImGui::GetCursorStartPos().x;
    if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + width <= lineStart + tooltipWrapWidth())
        ImGui::SameLine();
    else
        // A wrapped row: a small gap, so the pill rows do not touch.
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::round(ImGui::GetFontSize() * 0.25f));
}

IdCopyChoice idCopyChoice(const std::string& hex, bool longId, bool onPrefix, bool shift)
{
    // A long ID: its 7-character prefix copies the short ID, the rest copies the full ID. A short ID: any part
    // copies the 7 characters, and Shift copies the full ID.
    const bool full = longId ? !onPrefix : shift;
    if (full)
        return {"Copy full ID", hex};
    const std::string part = hex.substr(0, kShortIdLength);
    return {"Copy " + part, part};
}

IdCopyChoice idCopyChoiceKeyboard(const std::string& hex, bool shift)
{
    // No click to tell the part: the 7 characters; Shift gives the full ID of a long ID too.
    return idCopyChoice(hex, false, false, shift);
}

namespace {

// What the open ID context menu was opened on, fixed on its first frame (one such menu is open at a time).
struct IdCopyOpen {
    bool keyboard = false;
    bool onPrefix = false;
    bool shift = false;
    int target = -1; // the ID of several that was clicked (captureTargets)
};
IdCopyOpen g_idCopyOpen;

// The X range of an ID's whole text and of its highlighted prefix; ImVec2() for both = an ID without a range of its
// own (nothing to copy).
struct IdCopyTarget {
    ImVec2 text;
    ImVec2 prefix;
};

// On the first frame of an ID's context menu: records whether the right click that opened it was inside
// `prefixRange` and whether Shift was held, and keeps both while the menu stays open. A menu opened from the
// keyboard (Alt+Space) has no click.
void captureClick(const ImVec2& prefixRange)
{
    if (!ImGui::IsWindowAppearing())
        return;
    // A context menu opens on the release of the right button (Blame's gutter menu on its press) and shows in the
    // same call; one opened from the keyboard has no click.
    const float x = ImGui::GetIO().MousePos.x;
    g_idCopyOpen.keyboard = !ImGui::IsMouseReleased(ImGuiMouseButton_Right) && !ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    g_idCopyOpen.onPrefix = !g_idCopyOpen.keyboard && x >= prefixRange.x && x < prefixRange.y;
    g_idCopyOpen.shift = ImGui::GetIO().KeyShift;
    g_idCopyOpen.target = -1;
}

// captureClick for a menu over several IDs. Returns the index of the ID the right click was on, or -1 for a click
// elsewhere on the row or a menu opened from the keyboard; the prefix range that counts is that ID's.
int captureTargets(std::span<const IdCopyTarget> ids)
{
    if (ImGui::IsWindowAppearing()) {
        captureClick(ImVec2());
        const float x = ImGui::GetIO().MousePos.x;
        int i = 0;
        for (const IdCopyTarget& id : ids) {
            if (!g_idCopyOpen.keyboard && x >= id.text.x && x < id.text.y) {
                g_idCopyOpen.target = i;
                g_idCopyOpen.onPrefix = x >= id.prefix.x && x < id.prefix.y;
                break;
            }
            ++i;
        }
    }
    return g_idCopyOpen.target;
}

// The item for what captureClick / captureTargets recorded, with the stable ID "###copy_id". `longId` is a full
// ID (its highlighted prefix is the 7 characters) rather than a short one (7 characters). Shift counts when it
// was held as the menu opened or while it is open (a menu opened from the keyboard). `what` names the ID in the
// label ("Copy old
// a1b2c3d", "Copy old full ID") for a menu with a second item. Returns true when clicked (after copying).
bool copyItem(const std::string& hex, bool longId, bool enabled = true, const char* what = nullptr)
{
    const bool shift = g_idCopyOpen.shift || ImGui::GetIO().KeyShift;
    IdCopyChoice choice = g_idCopyOpen.keyboard ? idCopyChoiceKeyboard(hex, shift)
                                                : idCopyChoice(hex, longId, g_idCopyOpen.onPrefix, shift);
    if (what)
        choice.label.insert(std::string("Copy ").size(), std::string(what) + " ");
    if (!menuItem(ICON_MS_CONTENT_COPY, (choice.label + "###copy_id").c_str(), nullptr, false, enabled))
        return false;
    ImGui::SetClipboardText(choice.text.c_str());
    return true;
}

} // namespace

void captureIdCopyClick(const IdSlot& slot) { captureClick(slot.prefix); }

bool idCopyMenuItem(const std::string& hex, bool enabled) { return copyItem(hex, false, enabled); }

IdSlot idSlotAt(float left, std::string_view shown, size_t lead)
{
    const char* text = shown.data();
    return {ImVec2(left, left + ImGui::CalcTextSize(text, text + shown.size()).x),
        ImVec2(left, left + ImGui::CalcTextSize(text, text + std::min(lead, shown.size())).x)};
}

IdSlot rowIdText(const std::string& hex, const char* id, bool full)
{
    if (full)
        fullIdText(hex, id);
    else
        shortIdText(hex, id);
    const ImVec2 prefix = lastIdPrefixRange();
    return {ImVec2(prefix.x, ImGui::GetItemRectMax().x), prefix};
}

IdSlot commitId(const std::string& hex, const char* id, const IdOptions& options)
{
    if (options.full)
        fullIdText(hex, id, true);
    else
        shortIdText(hex, id, true);
    const ImVec2 prefix = lastIdPrefixRange();
    const IdSlot slot{ImVec2(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().x), prefix};
    if (beginContextMenu((std::string("##") + id + "_menu").c_str())) {
        captureClick(prefix);
        copyItem(hex, options.full);
        ImGui::EndPopup();
    }
    return slot;
}

void idCopyMenuItems(std::initializer_list<IdMenuEntry> entries)
{
    if (entries.size() == 0)
        return;
    // An ID that is not offered has no range of its own, so a click never lands on it.
    std::vector<IdCopyTarget> targets;
    for (const IdMenuEntry& e : entries)
        targets.push_back(e.enabled ? IdCopyTarget{e.slot.text, e.slot.prefix} : IdCopyTarget{});
    const int clicked = captureTargets(targets);
    if (clicked >= 0) {
        copyItem((entries.begin() + clicked)->hex, false);
        return;
    }
    copyItem(entries.begin()->hex, false, entries.begin()->enabled);
    int i = 0;
    for (const IdMenuEntry& e : entries) {
        if (i++ == 0 || !e.enabled)
            continue;
        if (e.what)
            ImGui::PushID(e.what);
        else
            ImGui::PushID(i);
        copyItem(e.hex, false, true, e.what);
        ImGui::PopID();
    }
}

void spinner(const char* id, float radius)
{
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const ImVec2 size(radius * 2, ImGui::GetFrameHeight());
    ImGui::InvisibleButton(id, size);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 c(pos.x + radius, pos.y + size.y * 0.5f);
    requestAnimation();
    const float t = static_cast<float>(ImGui::GetTime()) * 6.0f;
    const int segments = 24;
    dl->PathClear();
    for (int i = 0; i <= segments; ++i) {
        const float a = t + static_cast<float>(i) / segments * 4.2f;
        dl->PathLineTo(ImVec2(c.x + std::cos(a) * radius, c.y + std::sin(a) * radius));
    }
    dl->PathStroke(ImGui::GetColorU32(ImGuiCol_Text), 0, radius * 0.35f);
}

#ifdef GGUI_ENABLE_IMGUI_TEST_ENGINE
TestLaunchLog* testLaunchLog = nullptr;
#endif

void openInFileManager(const std::filesystem::path& path)
{
#ifdef GGUI_ENABLE_IMGUI_TEST_ENGINE
    if (testLaunchLog) {
        testLaunchLog->folders.push_back(path);
        return;
    }
#endif
    // Explorer opens Documents for a path with '/': it needs backslashes.
    std::filesystem::path preferred = path;
    const std::string p = preferred.make_preferred().string();
    std::thread([p] {
#ifdef _WIN32
        gg::RunRequest r;
        r.args = {"explorer", p};
        r.gitEnvironment = false;
        gg::run(r);
#else
        gg::RunRequest r;
        r.args = {"xdg-open", p};
        r.gitEnvironment = false;
        r.cLocale = false;
        gg::run(r);
#endif
    }).detach();
}

void helpMarker(const char* text)
{
    ImGui::TextDisabled("(?)");
    if (itemHoveredForTooltip())
        tooltip("%s", text);
}

std::string dateText(std::int64_t unixSeconds) { return core::formatTime(unixSeconds); }

bool hotkey(ImGuiKeyChord chord, ImGuiInputFlags flags, ImGuiID owner)
{
    const ImGuiID id = owner ? owner : ImGui::GetCurrentContext()->CurrentFocusScopeId;
    if (!ImGui::Shortcut(chord, flags, id))
        return false;
    // Only the key is locked: locking a modifier would make io.KeyAlt / KeyMods read as released while
    // it is held. Shortcut() already claimed the mods (so releasing Alt does not toggle the menu layer).
    ImGui::SetKeyOwner((ImGuiKey)(chord & ~ImGuiMod_Mask_), id,
        (chord & ImGuiMod_Alt) ? ImGuiInputFlags_LockUntilRelease : ImGuiInputFlags_LockThisFrame);
    return true;
}

bool contextMenuKeyPressed()
{
    if (!ImGui::IsItemFocused() || ImGui::GetIO().WantTextInput)
        return false;
    return hotkey(ImGuiMod_Alt | ImGuiKey_Space, ImGuiInputFlags_RouteFocused, ImGui::GetItemID());
}

PressSource pressSource()
{
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    const ImGuiID id = ImGui::GetItemID();
    if (g.NavJustMovedToId == id)
        return PressSource::NavMove;
    if (g.NavActivateId == id)
        return PressSource::NavActivate;
    return PressSource::Mouse;
}

ImGuiKeyChord pressMods()
{
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    return g.NavJustMovedToId == ImGui::GetItemID() ? g.NavJustMovedToKeyMods : g.IO.KeyMods;
}

void flattenNextTable()
{
    // BeginTable reads the next-window data for its scroll child; ASSIGN the flags (OR would inherit stale ones).
    ImGuiContext& g = *ImGui::GetCurrentContext();
    g.NextWindowData.HasFlags |= ImGuiNextWindowDataFlags_HasChildFlags;
    g.NextWindowData.ChildFlags = ImGuiChildFlags_NavFlattened;
}

namespace {
struct OpenList {
    ImVec2 maxPos; // the window's CursorMaxPos before the child
    float overhang; // how far the child reaches below the content area
};
std::vector<OpenList> g_openLists;
}

void beginListChild(const char* name, float width)
{
    // The child spans the window edge to edge (the scrollbar sits at the edge) and carries the window's own
    // horizontal padding, so its rows sit where they would directly in the window and what they draw past
    // their rect (the current-branch outline, the selection highlight) is not clipped at the child's edge.
    // Vertically it grows by a row's reach past its text (the larger half of the item spacing) and a pixel on
    // both sides: the highlight and the outline of the first and last row.
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const float spacing = ImGui::GetStyle().ItemSpacing.y;
    const ImVec2 pad(window->WindowPadding.x, spacing - std::trunc(spacing * 0.5f) + 1.0f);
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const ImVec2 size((width > 0.0f ? width : avail.x) + 2.0f * pad.x, std::max(avail.y + 2.0f * pad.y, 1.0f));
    g_openLists.push_back({window->DC.CursorMaxPos, pad.y});
    ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPosX() - pad.x, ImGui::GetCursorPosY() - pad.y));
    // No child background of its own: the rows sit on the window, as they did before the list was a child.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, pad);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    ImGui::BeginChild(name, size, ImGuiChildFlags_NavFlattened | ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

void endListChild()
{
    ImGui::EndChild();
    // The child overhangs the content area by the padding: that must neither make the window scrollable nor
    // leave the cursor (and so a group around the list) below the content. Its item rect, which an
    // EndGroup() takes in, is the part inside the content area. That area ends at the content region, not at
    // WorkRect: ImGui stretches WorkRect to last frame's content size, so after the window shrank, clamping to
    // it would keep the old, larger content size alive and the window would stay scrollable by the difference.
    ImGuiWindow* window = ImGui::GetCurrentWindow();
    const ImRect area(window->WorkRect.Min, ImVec2(window->WorkRect.Max.x, window->ContentRegionRect.Max.y));
    ImRect& item = ImGui::GetCurrentContext()->LastItemData.Rect;
    item.ClipWith(area);
    const OpenList open = g_openLists.back();
    g_openLists.pop_back();
    window->DC.CursorPos.y -= open.overhang;
    window->DC.CursorMaxPos = ImVec2(std::max(open.maxPos.x, std::min(window->DC.CursorMaxPos.x, area.Max.x)),
        std::max(open.maxPos.y, std::min(window->DC.CursorMaxPos.y, area.Max.y)));
}

void beginList(float width)
{
    const ImGuiID windowId = ImGui::GetCurrentWindow()->ID;
    beginListChild("##list", width);
    ImGui::PushOverrideID(windowId);
}

void endList()
{
    ImGui::PopID();
    endListChild();
}

void openPopupBelowItem(ImGuiID id, ImGuiPopupFlags flags)
{
    ImGui::OpenPopupEx(id, flags);
    ImGuiContext& g = *ImGui::GetCurrentContext();
    if (!g.OpenPopupStack.empty() && g.OpenPopupStack.back().PopupId == id)
        g.OpenPopupStack.back().OpenPopupPos = ImVec2(g.LastItemData.Rect.Min.x, g.LastItemData.Rect.Max.y);
}

bool beginContextMenu(const char* strId, ImGuiPopupFlags flags)
{
    if (contextMenuKeyPressed())
        openPopupBelowItem(strId ? ImGui::GetID(strId) : ImGui::GetItemID(), flags);
    return ImGui::BeginPopupContextItem(strId, flags);
}

} // namespace ggui
