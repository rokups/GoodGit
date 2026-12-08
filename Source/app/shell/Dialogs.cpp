#include "shell/Dialogs.hpp"
#include "shell/Theme.hpp"
#include "shell/Widgets.hpp"

#include "shell/Session.hpp"
#include "util/Ui.hpp"

#include <libgg/GitRunner.hpp>

#include <IconsMaterialSymbols.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <imgui_stdlib.h>

#include <algorithm>
#include <cfloat>

namespace ggui {

namespace {

// The icon for a dialog button, from its label's verb (the label, and so the ID, stays as is).
const char* dialogButtonIcon(const FormButton& button, const std::string& shownLabel)
{
    if (button.icon)
        return button.icon;
    static const std::pair<const char*, const char*> verbs[] = {
        {"Cancel", ICON_MS_CLOSE},
        {"Close", ICON_MS_CLOSE},
        {"Not now", ICON_MS_SCHEDULE},
        {"Never", ICON_MS_BLOCK},
        {"Ignore", ICON_MS_VISIBILITY_OFF},
        {"Quit", ICON_MS_LOGOUT},
        {"OK", ICON_MS_CHECK},
        {"Commit", ICON_MS_CHECK},
        {"Amend", ICON_MS_EDIT},
        {"Apply", ICON_MS_CHECK},
        {"Set", ICON_MS_CHECK},
        {"Save", ICON_MS_SAVE},
        {"Stash", ICON_MS_INVENTORY_2},
        {"Push", ICON_MS_UPLOAD},
        {"Create", ICON_MS_ADD},
        {"Add", ICON_MS_ADD},
        {"Clone", ICON_MS_DOWNLOAD},
        {"Install", ICON_MS_DOWNLOAD},
        {"Rename", ICON_MS_DRIVE_FILE_RENAME_OUTLINE},
        {"Move", ICON_MS_DRIVE_FILE_MOVE},
        {"Replace", ICON_MS_SWAP_HORIZ},
        {"Retry", ICON_MS_REFRESH},
        {"Discard", ICON_MS_UNDO},
        {"Delete", ICON_MS_DELETE},
        {"Delete remote", ICON_MS_DELETE},
        {"Forget local", ICON_MS_DELETE},
        {"Forget local and delete remote", ICON_MS_DELETE},
        {"Remove remote", ICON_MS_DELETE},
        {"Delete changes and remove", ICON_MS_DELETE},
        {"Drop", ICON_MS_DELETE},
        {"Clear all", ICON_MS_DELETE_SWEEP},
        {"Clean up", ICON_MS_CLEANING_SERVICES},
        {"Copy message", ICON_MS_CONTENT_COPY},
    };
    for (const auto& [label, icon] : verbs)
        if (shownLabel == label)
            return icon;
    return nullptr;
}

// The line under a commit input: the commit it names (id dimmed), or why there is none.
void drawCommitPreview(Field& f)
{
    if (!f.resolve)
        return;
    const auto revision = f.revision ? f.revision() : std::pair<size_t, size_t>{};
    if (!f.previewValid || f.previewFor != f.text || f.previewRevision != revision) {
        f.preview = f.resolve(f.text);
        f.previewFor = f.text;
        f.previewRevision = revision;
        f.previewValid = true;
    }
    const CommitPreview& p = f.preview;
    const float width = ImGui::GetContentRegionAvail().x;
    if (!p.found) {
        ImGui::PushStyleColor(ImGuiCol_Text, p.warning ? theme().palette().warning
                                                                              : ImGui::GetColorU32(ImGuiCol_TextDisabled));
        ImGui::TextUnformatted(fitText(p.line(), width).c_str());
        ImGui::PopStyleColor();
        return;
    }
    if (!p.prefix.empty()) {
        ImGui::TextDisabled("%s", p.prefix.c_str());
        ImGui::SameLine(0, 0);
    }
    ImGui::TextDisabled("%s", p.shortId.c_str());
    ImGui::SameLine();
    ImGui::TextUnformatted(fitText(std::string(firstLine(p.subject)), std::max(ImGui::GetContentRegionAvail().x, ImGui::GetFontSize() * 6)).c_str());
}

} // namespace

const Field* Form::field(const std::string& id) const
{
    for (const auto& f : fields)
        if (f.id == id)
            return &f;
    return nullptr;
}

std::string Form::text(const std::string& id) const
{
    const Field* f = field(id);
    return f ? f->text : std::string();
}

bool Form::checked(const std::string& id) const
{
    const Field* f = field(id);
    return f && f->checked;
}

int Form::choice(const std::string& id) const
{
    const Field* f = field(id);
    return f ? f->choice : 0;
}

void Field::setOptions(std::vector<std::string> names)
{
    std::vector<char> kept(names.size(), 0);
    for (size_t i = 0; i < names.size(); ++i) {
        const auto it = std::find(options.begin(), options.end(), names[i]);
        const size_t old = static_cast<size_t>(it - options.begin());
        if (it != options.end() && old < checks.size())
            kept[i] = checks[old];
    }
    options = std::move(names);
    checks = std::move(kept);
    m_shownValid = false;
}

const std::vector<int>& Field::shownOptions()
{
    if (m_shownValid && m_shownOf == options.size() && m_shownFor == filter.text)
        return m_shown;
    ++g_fieldFilterRuns;
    m_shown.clear();
    const FilterExpr& expr = filter.expr();
    for (size_t k = 0; k < options.size(); ++k)
        if (expr.matches(options[k]))
            m_shown.push_back(static_cast<int>(k));
    m_shownFor = filter.text;
    m_shownOf = options.size();
    m_shownValid = true;
    return m_shown;
}

std::vector<std::string> Form::checkedOptions(const std::string& id) const
{
    std::vector<std::string> out;
    const Field* f = field(id);
    if (!f)
        return out;
    for (size_t i = 0; i < f->options.size() && i < f->checks.size(); ++i)
        if (f->checks[i])
            out.push_back(f->options[i]);
    return out;
}

void Dialogs::open(Form form) { m_queue.push_back(std::move(form)); }

void Dialogs::draw()
{
    if (m_queue.empty())
        return;
    Form& form = m_queue.front();
    if (!m_opened) {
        ImGui::OpenPopup(form.title.c_str());
        m_opened = true;
        m_focusFirst = true;
    }
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    // Fields fill the dialog width; a dialog with a multi-line field starts wider.
    const bool multiline = std::any_of(form.fields.begin(), form.fields.end(),
        [](const Field& f) { return f.kind == Field::Multiline; });
    ImGui::SetNextWindowSizeConstraints(ImVec2(ImGui::GetFontSize() * (multiline ? 38 : 30), 0), ImVec2(vp->WorkSize.x * 0.9f, vp->WorkSize.y * 0.9f));
    bool keepOpen = true;
    if (!ImGui::BeginPopupModal(form.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        // Closed by ImGui (should not happen for modals without a close button).
        m_queue.erase(m_queue.begin());
        m_opened = false;
        return;
    }
    if (form.onFrame)
        form.onFrame(form);
    if (form.icon) {
        ImGui::PushStyleColor(ImGuiCol_Text, theme().palette().errorText);
        ImGui::TextUnformatted(form.icon);
        ImGui::PopStyleColor();
        ImGui::SameLine();
    }
    if (!form.message.empty()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 40);
        ImGui::TextUnformatted(form.message.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
    }
    for (size_t i = 0; i < form.revealRows.size(); ++i) {
        const auto& [text, id] = form.revealRows[i];
        ImGui::TextUnformatted(text.c_str());
        if (id.empty())
            continue;
        ImGui::SameLine();
        ImGui::PushID(("reveal_" + std::to_string(i)).c_str());
        if (smallButton(ICON_MS_MY_LOCATION, "Reveal") && form.onReveal) {
            form.onReveal(id);
            keepOpen = false;
        }
        ImGui::PopID();
    }
    bool enterPressed = false;
    const bool focusNamed = std::any_of(form.fields.begin(), form.fields.end(), [](const Field& f) { return f.focus; });
    for (size_t i = 0; i < form.fields.size(); ++i) {
        Field& f = form.fields[i];
        if (f.visible && !f.visible(form))
            continue;
        const std::string id = "##" + f.id;
        if (m_focusFirst && (!focusNamed || f.focus)
            && (f.kind == Field::Text || f.kind == Field::Commit || f.kind == Field::Password || f.kind == Field::Multiline)) {
            ImGui::SetKeyboardFocusHere();
            m_focusFirst = false;
        }
        switch (f.kind) {
        case Field::Text:
        case Field::Commit:
        case Field::Password:
            if (!f.label.empty())
                ImGui::TextUnformatted(f.label.c_str());
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::InputTextWithHint(id.c_str(), f.hint.c_str(), &f.text,
                    ImGuiInputTextFlags_EnterReturnsTrue | (f.kind == Field::Password ? ImGuiInputTextFlags_Password : 0)))
                enterPressed = true;
            if (f.kind == Field::Commit)
                drawCommitPreview(f);
            break;
        case Field::Multiline:
            if (const std::string label = f.labelFn ? f.labelFn(form) : f.label; !label.empty())
                ImGui::TextUnformatted(label.c_str());
            ImGui::InputTextMultiline(id.c_str(), &f.text, ImVec2(-FLT_MIN, ImGui::GetTextLineHeight() * 8));
            break;
        case Field::Check: {
            const std::string reason = f.disabledReason ? f.disabledReason(form) : std::string();
            ImGui::BeginDisabled(!reason.empty());
            if (ImGui::Checkbox((f.label + id).c_str(), &f.checked) && f.onChange)
                f.onChange(form);
            ImGui::EndDisabled();
            if (!reason.empty() && itemHoveredForTooltip(ImGuiHoveredFlags_AllowWhenDisabled))
                tooltip("%s", reason.c_str());
            break;
        }
        case Field::Combo: {
            ImGui::SetNextItemWidth(std::max(ImGui::GetFontSize() * 12,
                ImGui::GetContentRegionAvail().x - labelledWidth(0.0f, f.label.c_str())));
            const char* preview = f.options.empty() ? "" : f.options[static_cast<size_t>(f.choice)].c_str();
            if (ImGui::BeginCombo((f.label + id).c_str(), preview)) {
                bool pickFirst = false;
                if (f.filterable) {
                    if (ImGui::IsWindowAppearing()) {
                        f.filter.text.clear();
                        ImGui::SetKeyboardFocusHere();
                    }
                    ImGui::SetNextItemWidth(-FLT_MIN);
                    pickFirst = ImGui::InputTextWithHint("##filter", ICON_MS_SEARCH " Filter", &f.filter.text,
                        ImGuiInputTextFlags_EnterReturnsTrue);
                }
                const std::vector<int>& shown = f.shownOptions();
                if (pickFirst && !shown.empty()) {
                    f.choice = shown.front();
                    ImGui::CloseCurrentPopup();
                }
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(shown.size()));
                while (clipper.Step())
                    for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                        const int k = shown[static_cast<size_t>(r)];
                        ++g_fieldRowsDrawn;
                        if (selectable(f.options[static_cast<size_t>(k)].c_str(), k == f.choice))
                            f.choice = k;
                    }
                ImGui::EndCombo();
            }
            break;
        }
        case Field::CheckList: {
            if (!f.label.empty())
                ImGui::TextUnformatted(f.label.c_str());
            f.checks.resize(f.options.size(), 0);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint(("##" + f.id + "_filter").c_str(), ICON_MS_SEARCH " Filter", &f.filter.text);
            if (ImGui::BeginChild(("##" + f.id + "_list").c_str(), ImVec2(-FLT_MIN, ImGui::GetTextLineHeightWithSpacing() * 8),
                    ImGuiChildFlags_Borders)) {
                if (f.options.empty())
                    ImGui::TextDisabled("%s", f.hint.c_str());
                const std::vector<int>& shown = f.shownOptions();
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(shown.size()));
                while (clipper.Step())
                    for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                        const size_t k = static_cast<size_t>(shown[static_cast<size_t>(r)]);
                        ++g_fieldRowsDrawn;
                        bool on = f.checks[k] != 0;
                        if (ImGui::Checkbox((f.options[k] + "##" + f.id + "_" + f.options[k]).c_str(), &on))
                            f.checks[k] = on ? 1 : 0;
                    }
            }
            ImGui::EndChild();
            break;
        }
        case Field::Info:
            ImGui::TextDisabled("%s", f.text.c_str());
            break;
        case Field::Warning: {
            const std::string text = f.live ? f.live() : f.text;
            if (text.empty())
                break;
            ImGui::PushStyleColor(ImGuiCol_Text, theme().palette().warning);
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 38);
            ImGui::TextUnformatted((std::string(ICON_MS_WARNING " ") + text).c_str());
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
            break;
        }
        }
    }
    ImGui::Spacing();
    ImGui::Separator();
    int clicked = -1;
    // The keyboard focus starts on the confirm button (the first), or on Cancel (the last) when the confirm
    // button is destructive. A text field that takes the focus first keeps it.
    const bool hasTextField = std::any_of(form.fields.begin(), form.fields.end(), [](const Field& f) {
        return f.kind == Field::Text || f.kind == Field::Commit || f.kind == Field::Password || f.kind == Field::Multiline;
    });
    const size_t focusButton = !form.buttons.empty() && form.buttons.front().danger ? form.buttons.size() - 1 : 0;
    bool focusDone = false;
    for (size_t b = 0; b < form.buttons.size(); ++b) {
        const FormButton& button = form.buttons[b];
        const std::string label = button.labelFn ? button.labelFn(form) : button.label;
        const bool enabled = !button.enabled || button.enabled(form);
        if (b)
            ImGui::SameLine();
        ImGui::BeginDisabled(!enabled);
        const char* icon = dialogButtonIcon(button, label);
        // The confirm button (the first) has the accent color; a destructive one has the danger color.
        const bool primary = b == 0 && !button.danger && form.buttons.size() > 1;
        if (button.danger)
            pushDangerColors();
        else if (primary)
            pushPrimaryColors();
        if (m_focusFirst && !hasTextField && b == focusButton && enabled) {
            focusDone = true;
            ImGui::SetKeyboardFocusHere();
            // Show the focus: Enter and Space press the focused button only while the nav cursor is visible.
            ImGui::GetCurrentContext()->NavCursorVisible = true;
        }
        if (icon ? ggui::button(icon, label.c_str()) : ImGui::Button(label.c_str()))
            clicked = static_cast<int>(b);
        if (button.danger)
            popDangerColors();
        else if (primary)
            popPrimaryColors();
        ImGui::EndDisabled();
        // Enter on a single-line field activates the first (primary) button.
        if (b == 0 && enabled && enterPressed)
            clicked = 0;
    }
    // A disabled focus button cannot take the focus: ask again on the next frame.
    if (focusDone)
        m_focusFirst = false;
    // Escape belongs to a combo or menu above the dialog: one that is still open (a filter field takes
    // the first Escape for itself) or that this very key press closed. Only then is it Cancel.
    const ImGuiContext& g = *ImGui::GetCurrentContext();
    const int depth = g.OpenPopupStack.Size;
    const bool popupAbove = depth > g.BeginPopupStack.Size || depth < m_popupDepth;
    m_popupDepth = depth;
    if (clicked < 0 && !popupAbove && ImGui::IsKeyPressed(ImGuiKey_Escape))
        clicked = static_cast<int>(form.buttons.size()) - 1; // last button = Cancel
    if (clicked >= 0 || !keepOpen) {
        std::function<void(Form&)> action;
        if (clicked >= 0)
            action = form.buttons[static_cast<size_t>(clicked)].action;
        Form done = std::move(form);
        m_queue.erase(m_queue.begin());
        m_opened = false;
        m_popupDepth = 0;
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        if (action)
            action(done);
        return;
    }
    ImGui::EndPopup();
}

void Dialogs::pushRefused(Session& session, const std::string& message, const std::string& detail)
{
    Form f;
    f.title = "Push refused";
    f.message = detail.empty() ? message + "." : message + ". Resolve them first."; // a refusal with a list is a conflict one
    for (const auto& line : gg::splitLines(detail)) {
        if (line.empty())
            continue;
        if (line[0] == ' ') {
            f.revealRows.emplace_back(line, "");
            continue;
        }
        const auto space = line.find(' ');
        const std::string id = line.substr(0, space);
        f.revealRows.emplace_back(line.substr(0, 10) + line.substr(space == std::string::npos ? line.size() : space), id);
    }
    // File rows are indented text only: drop their (empty) reveal target.
    Session* s = &session;
    f.onReveal = [s](const std::string& id) {
        if (!id.empty())
            s->revealCommit(core::Oid::fromHex(id));
    };
    f.buttons.push_back({"Close", {}});
    open(std::move(f));
}

} // namespace ggui
