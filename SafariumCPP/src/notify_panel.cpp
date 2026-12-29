#include "notify_panel.hpp"
#include "notify_bell_badge.hpp"
#include "settings_ui_state.hpp"
#include "toolbar_menu_style.hpp"
#include <algorithm>
#include <cmath>
#include <ctime>
#include <iomanip>
#include <sstream>

namespace safarium {
using namespace lg;
namespace {
constexpr const char* kUnitsSingular[] = {"Minute", "Hour", "Day", "Week", "Month"};
constexpr const char* kUnitsPlural[] = {"Minutes", "Hours", "Days", "Weeks", "Months"};
constexpr const char* kScheduleError = "Choose a valid interval and time, then try again.";
constexpr const char* kPastError = "Choose a time in the future for a one-time check.";
constexpr float kPanelWidth = 360;
constexpr float kControlHeight = 26;
std::string trim(const std::string& s) {
    auto first = s.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? "" : s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}
std::tm local(double epoch) {
    auto seconds = static_cast<std::time_t>(epoch);
    if (auto* tm = std::localtime(&seconds)) return *tm;
    return {};
}
DateTimeValue dateValue(double epoch) {
    auto tm = local(epoch);
    return {tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec};
}
std::optional<int> integer(const std::string& s) {
    auto clean = trim(s);
    if (clean.empty() || clean.size() > 4 || !std::all_of(clean.begin(), clean.end(), [](char c) { return c >= '0' && c <= '9'; })) return {};
    int value = 0;
    for (char c : clean) value = value * 10 + (c - '0');
    return value;
}
std::optional<double> dateAt(const DateTimeValue& date, int hour, int minute) {
    std::tm tm{};
    tm.tm_year = date.year - 1900; tm.tm_mon = date.month - 1; tm.tm_mday = date.day;
    tm.tm_hour = hour; tm.tm_min = minute; tm.tm_isdst = -1;
    const auto epoch = std::mktime(&tm);
    if (epoch < 0 || tm.tm_year != date.year - 1900 || tm.tm_mon != date.month - 1 ||
        tm.tm_mday != date.day || tm.tm_hour != hour || tm.tm_min != minute) return {};
    return double(epoch);
}
bool usesTime(NotifyFrequency unit) { return unit == NotifyFrequency::days || unit == NotifyFrequency::weeks || unit == NotifyFrequency::months; }
std::vector<std::string> wrap(Renderer& renderer, const std::string& s, float width, float size, FontWeight weight, size_t maxLines = 4) {
    std::vector<std::string> lines;
    std::string remaining = s;
    while (!remaining.empty() && lines.size() < maxLines) {
        if (renderer.measureTextWidth(remaining, size, weight) <= width) {
            lines.push_back(remaining);
            break;
        }
        size_t lastFit = 0, lastSpace = std::string::npos, n = 0;
        while (n < remaining.size()) {
            if (remaining[n] == ' ') lastSpace = n;
            ++n;
            while (n < remaining.size() && (static_cast<unsigned char>(remaining[n]) & 0xc0) == 0x80) ++n;
            if (renderer.measureTextWidth(remaining.substr(0, n), size, weight) > width) break;
            lastFit = n;
        }
        size_t cut = lastSpace != std::string::npos && lastSpace <= lastFit && lastSpace > 0 ? lastSpace : std::max(lastFit, size_t(1));
        while (cut < remaining.size() && (static_cast<unsigned char>(remaining[cut]) & 0xc0) == 0x80) ++cut;
        lines.push_back(remaining.substr(0, cut));
        remaining = trim(remaining.substr(cut));
    }
    return lines;
}
Vec4 clip(Rect r) { return {r.x, r.y, r.w, r.h}; }
}

void NotifyPanel::open(std::string url, NotifyMeStore& store, double now) {
    dismiss();
    if (!isNotifyPageURL(url)) return;
    ++generation_;
    store_ = &store;
    url_ = std::move(url);
    now_ = openedAt_ = now;
    stage_ = Stage::Edit;
    focus_ = Focus::Prompt;
    expanded_ = oneOff_ = false;
    editing_.reset();
    error_.clear(); displayedError_.clear(); submittedPrompt_.clear();
    promptArea_ = PromptField{};
    promptArea_.placeholder = "Describe a change…";
    promptArea_.config.fillColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
    promptArea_.config.borderColor = Vec4{};
    promptArea_.config.borderWidth = 0.f;
    promptArea_.config.focusBorderColor = Vec4{};
    promptArea_.config.focusBorderWidth = 0.f;
    promptArea_.config.focusHaloWidth = 0.f;
    promptArea_.config.showFocusRing = false;
    promptArea_.config.textColor = Vec4::hex(0x262626);
    promptArea_.config.placeholderColor = Vec4::rgba(0.45f, 0.45f, 0.45f, 1.f);
    promptArea_.onChange = [this](std::string) { error_.clear(); };
    expandSpring_.snap(0.f);
    timeRowSpring_.snap(1.f);
    modeThumbSpring_.snap(1.f);
    promptFocusAnim_ = 1.f;
    canSubmitAnim_ = 0.f;
    errorAnim_ = 0.f;
    badgeAnim_ = descriptionAnim_ = -1.f;
    spinnerAnim_ = 0.f;
    savedToastAnim_ = 0.f;
    animMoving_ = false;
    lastDrawTime_ = -1.f;
    interval_ = TextEditState{};
    interval_.alignment = TextEditState::Alignment::Center;
    interval_.maximumCharacters = 3;
    interval_.inputFilter = [](const std::string& input) {
        std::string result;
        for (char c : input) if (c >= '0' && c <= '9') result += c;
        return result;
    };
    date_ = DatePicker(DatePickerElements::YearMonthDay);
    timeField_ = DatePicker(DatePickerElements::HourMinute);
    for (auto* picker : {&date_, &timeField_}) {
        picker->config.bordered = false;
        picker->config.drawsBackground = false;
        picker->config.showFocusRing = false;
        picker->config.height = kControlHeight;
        picker->config.horizontalPadding = 7;
        picker->config.textColor = Vec4::hex(0x212121);
        picker->onChange = [this](const DateTimeValue&) { error_.clear(); };
    }
    auto today = dateValue(now);
    today.hour = today.minute = today.second = 0;
    date_.setRange(today, std::nullopt);
    auto tm = local(now);
    frequencyUnit_ = NotifyFrequency::days;
    schedule_ = {1, frequencyUnit_, tm.tm_hour, tm.tm_min, {}};
    synchronizeScheduleFields();
    sheet_.size = {kPanelWidth, 416};
    sheet_.style.cornerRadius = 36;
    sheet_.style.fillColor = Vec4::hex(0xececec);
    sheet_.style.shadowAlpha = .14f;
    sheet_.style.shadowBlur = 22;
    sheet_.style.shadowOffsetY = 8;
    sheet_.dismissOnOutsideClick = false;
    layout_ = {};
    sheet_.open();
}

void NotifyPanel::openEditing(const NotifyMeTask& task, NotifyMeStore& store, double now) {
    open(task.url, store, now);
    if (!isOpen()) return;
    editing_ = task;
    configureDestructiveGlassCapsuleButton(deleteBtn_, "Delete", 28.f);
    deleteBtn_.config.fontWeight = FontWeight::Medium;
    deleteBtn_.config.onClick = [this] { deleteReminder(); };
    deleteBtn_.frame = {};
    deleteBtn_.setEnabled(true);
    promptArea_.setValue(task.prompt);
    schedule_ = task.schedule;
    frequencyUnit_ = task.schedule.unit;
    oneOff_ = task.schedule.isOneOff();
    modeThumbSpring_.snap(oneOff_ ? 0.f : 1.f);
    timeRowSpring_.snap((oneOff_ || usesTime(frequencyUnit_)) ? 1.f : 0.f);
    canSubmitAnim_ = trim(task.prompt).empty() ? 0.f : 1.f;
    synchronizeScheduleFields();
}

void NotifyPanel::dismiss(bool notifyClosed) {
    const bool wasOpen = sheet_.isOpen();
    ++generation_;
    unitPopup_.close();
    sheet_.dismiss();
    pressed_ = PressTarget::None;
    deleteBtn_.blur();
    cancelBtn_.blur();
    cancelBtn_.setEnabled(true);
    doneBtn_.blur();
    store_ = nullptr;
    focus_ = Focus::None;
    // Keep the editor footer intact during the sheet's closing animation.
    // open() clears the saved task before starting another session.
    methodAlert_.dismiss();
    url_.clear();
    if (notifyClosed && wasOpen && onDismiss) onDismiss();
}

bool NotifyPanel::validateReminder() {
    if (!store_) return false;
    const auto* current = store_->taskForURL(url_);
    if (editing_ ? current && current->sameConfiguration(*editing_) : !current) return true;
    error_ = "This alert has changed. Close the editor and try again.";
    stage_ = Stage::Edit;
    return false;
}

void NotifyPanel::deleteReminder() {
    if (!isOpen() || stage_ != Stage::Edit || !editing_ || !validateReminder()) return;
    if (!store_->removeTask(editing_->id)) {
        error_ = "This alert could not be deleted. Try again.";
        return;
    }
    dismiss(true);
}

void NotifyPanel::tick(double now) {
    if (!isOpen()) return;
    now_ = now;
    if (stage_ == Stage::Saved && now - savedAt_ >= 1.8) dismiss(true);
}

float NotifyPanel::editTime() const { return float(std::max(0., now_ - openedAt_)); }
TextEditState* NotifyPanel::focusedField() {
    switch (focus_) {
    case Focus::Prompt: return &promptArea_.editor;
    case Focus::Interval: return &interval_;
    default: return nullptr;
    }
}

void NotifyPanel::setFocus(Focus focus, bool selectAll) {
    if (focus_ == Focus::Interval && focus != focus_) interval_.setText(std::to_string(std::clamp(integer(interval_.text).value_or(1), 1, 999)));
    if (auto* field = focusedField()) field->handleMouseUp();
    if (focus != Focus::Prompt) promptArea_.blur();
    focus_ = focus;
    if (focus == Focus::Prompt) promptArea_.focus();
    date_.setFocused(focus == Focus::Date);
    timeField_.setFocused(focus == Focus::Time);
    if (auto* field = focusedField(); field && selectAll) field->selectAll(editTime());
}

void NotifyPanel::synchronizeScheduleFields() {
    interval_.setText(std::to_string(schedule_.interval));
    auto date = dateValue(schedule_.onceAt.value_or(now_));
    date_.setValue(date);
    date.hour = schedule_.hour;
    date.minute = schedule_.minute;
    timeField_.setValue(date);
}

bool NotifyPanel::readSchedule(bool reportError) {
    NotifySchedule next = schedule_;
    next.interval = std::clamp(integer(interval_.text).value_or(1), 1, 999);
    next.unit = frequencyUnit_;
    if (oneOff_ || usesTime(next.unit)) {
        next.hour = timeField_.value().hour;
        next.minute = timeField_.value().minute;
    }
    if (oneOff_) {
        next.onceAt = dateAt(date_.value(), next.hour, next.minute);
        if (!next.onceAt) { if (reportError) error_ = kScheduleError; return false; }
        next.interval = 1; next.unit = NotifyFrequency::days;
    } else next.onceAt.reset();
    if (!next.isValid()) { if (reportError) error_ = kScheduleError; return false; }
    schedule_ = next;
    if (reportError && next.onceAt && *next.onceAt <= now_ + 30 && !(editing_ && editing_->schedule == next)) {
        error_ = kPastError;
        return false;
    }
    return true;
}

void NotifyPanel::chooseOneOff(bool oneOff) {
    if (oneOff == oneOff_) return;
    setFocus(Focus::None);
    if (oneOff) {
        // A time that has passed is moved to the next full hour, as in Swift.
        auto moment = dateAt(date_.value(), schedule_.hour, schedule_.minute);
        if (!moment || *moment <= now_) {
            auto tm = local(now_);
            tm.tm_hour += 1; tm.tm_min = tm.tm_sec = 0; tm.tm_isdst = -1;
            moment = double(std::mktime(&tm));
        }
        date_.setValue(dateValue(*moment));
        timeField_.setValue(dateValue(*moment));
    }
    oneOff_ = oneOff;
    error_.clear();
    readSchedule(false);
}

void NotifyPanel::openUnitMenu() {
    configureSettingsPopup(unitPopup_);
    unitPopup_.config.cornerRadius = 7.f;
    unitPopup_.config.fontSize = 13.5f;
    unitPopup_.contextMenu.items.clear();
    const int interval = integer(interval_.text).value_or(1);
    for (int i = 0; i < 5; ++i)
        unitPopup_.addItem(interval == 1 ? kUnitsSingular[i] : kUnitsPlural[i], i + 1);
    unitPopup_.setValue(int(frequencyUnit_) + 1);
    unitPopup_.onCommit = [this](int id) {
        if (id >= 1 && id <= 5) {
            frequencyUnit_ = static_cast<NotifyFrequency>(id - 1);
            error_.clear();
            readSchedule(false);
        }
    };
}

void NotifyPanel::submit() {
    if (stage_ != Stage::Edit || !validateReminder()) return;
    auto prompt = trim(promptArea_.value());
    if (prompt.empty()) return;
    error_.clear();
    setFocus(Focus::None);
    if (!readSchedule(true)) return;
    submittedPrompt_ = std::move(prompt);
    deleteBtn_.setEnabled(false);
    stage_ = Stage::Analyzing;
    ++generation_;
    if (onAnalyze) onAnalyze(submittedPrompt_);
    else resolveError("The page could not be checked. Return to the page and try again.");
}

void NotifyPanel::resolve(const NotifyPlan& plan, const NotifyTarget& target, const NotifySample& sample) {
    if (!isOpen() || stage_ != Stage::Analyzing) return;
    const auto digest = sample.digest();
    const auto matching = plan.condition.matches(sample, digest);
    if (plan.summary.empty() || target.selector.empty() || !plan.condition.isValid() || !matching) {
        resolveError("This page changed during setup. Return to the page and try again.");
        return;
    }
    NotifyMeTask task;
    if (editing_) task.id = editing_->id;
    task.url = url_;
    task.prompt = submittedPrompt_;
    task.summary = plan.summary;
    task.target = target;
    task.condition = plan.condition;
    task.schedule = schedule_;
    task.previousDigest = digest;
    task.wasMatching = *matching;
    saveResolved(std::move(task));
}
void NotifyPanel::resolveReview(uint64_t generation,std::string summary,NotifyAIDestination destination,std::vector<std::string> evidence) {
    if(generation!=generation_||!isOpen()||stage_!=Stage::Analyzing)return;
    NotifyMeTask task;
    if(editing_)task.id=editing_->id;
    task.url=url_;task.prompt=submittedPrompt_;task.summary=std::move(summary);
    task.aiDestination=std::move(destination);task.priorEvidence=std::move(evidence);
    task.schedule=schedule_;
    saveResolved(std::move(task));
}
void NotifyPanel::offerMethods(std::string localRule, std::string provider,
                               std::function<void(Method)> choose) {
    if (!isOpen() || stage_ != Stage::Analyzing) return;
    stage_ = Stage::Choosing;
    AlertOptions alert;
    alert.headline = "Set Up Alert";
    alert.informativeText = localRule.empty() ? "Local Parser couldn’t identify an exact rule on this page." : localRule;
    alert.informativeText += provider.empty() ? " Set up AI in Settings to use it."
        : " AI sends your request, site name and relevant page text to " + provider + " for setup and any AI checks.";
    alert.actions = {{2, "AI", AlertActionRole::Default, !provider.empty()},
                     {1, "Local Parser", AlertActionRole::Normal, !localRule.empty()}};
    methodAlert_.presentAlert(notifyBellGlyphImage(92.f), alert, [this, choose = std::move(choose)](AlertResult result) {
        if (result.kind != AlertResultKind::Action) {
            stage_ = Stage::Edit;
            setFocus(Focus::Prompt);
            return;
        }
        stage_ = Stage::Analyzing;
        choose(result.actionID == 1 ? Method::Local : Method::AI);
    }, "Local Parser checks exact text, numbers and times on your device. It is disabled when the rule or page element is unclear. "
       "AI can interpret more complex requests. It can create a local rule or send page text to your provider at each check.");
}

void NotifyPanel::resolveError(std::string message) {
    if (!isOpen() || stage_ != Stage::Analyzing) return;
    stage_ = Stage::Edit;
    error_ = std::move(message);
    setFocus(Focus::Prompt);
}
void NotifyPanel::resolve(uint64_t generation, const NotifyPlan& plan, const NotifyTarget& target, const NotifySample& sample) {
    if (generation == generation_) resolve(plan, target, sample);
}
void NotifyPanel::resolveError(uint64_t generation, std::string message) {
    if (generation == generation_) resolveError(std::move(message));
}

void NotifyPanel::saveResolved(NotifyMeTask task) {
    // Setup may finish after a different window edited or deleted this alert.
    if (!validateReminder()) return;
    auto saved = store_->saveTask(std::move(task), now_);
    if (!saved) {
        error_ = "This notification could not be saved. Try again.";
        stage_ = Stage::Edit;
        return;
    }
    error_.clear();
    stage_ = Stage::Saved;
    savedAt_ = now_;
    if (onSaved) onSaved(*saved);
}

bool NotifyPanel::input(const InputEvent& e, double now) {
    glassPress_.input(e);
    tick(now);
    if (!isOpen()) return false;
    using E = InputEvent;
    continueSheetDrag(sheet_, e);
    if (methodAlert_.isRendered()) { methodAlert_.input(e, editTime()); return true; }
    if (e.type == E::FocusGained) {
        return false;
    }
    if (e.type == E::FocusLost || e.type == E::Cancel) {
        unitPopup_.close();
        pressed_ = PressTarget::None;
        deleteBtn_.input(e);
        cancelBtn_.input(e);
        doneBtn_.input(e);
        if (auto* field = focusedField()) field->handleMouseUp();
        date_.input(e); timeField_.input(e);
        return false;
    }
    if (e.type == E::ContextMenu) {
        deleteBtn_.blur();
        return true;
    }
    if (unitPopup_.isOpen()) {
        ElementContext popupCtx{};
        popupCtx.vpW = width_;
        popupCtx.vpH = height_;
        popupCtx.mouse = {e.x, e.y};
        unitPopup_.input(e, popupCtx);
        return true;
    }
    if (e.type == E::KeyDown) {
        if (e.keyCode == KeyCode::Escape) { dismiss(true); return true; }
        if ((e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter) &&
            !(e.shift && focus_ == Focus::Prompt)) { submit(); return true; }
        if (stage_ != Stage::Edit) return true;
        if (focus_ == Focus::Date && date_.input(e)) return true;
        if (focus_ == Focus::Time && timeField_.input(e)) return true;
        if (e.keyCode == KeyCode::Tab) {
            std::vector<Focus> order{Focus::Prompt};
            if (expanded_) {
                order.push_back(oneOff_ ? Focus::Date : Focus::Interval);
                if (oneOff_ || usesTime(frequencyUnit_)) order.push_back(Focus::Time);
            }
            auto current = std::find(order.begin(), order.end(), focus_);
            int index = current == order.end() ? 0 : int(current - order.begin());
            index = (index + (e.shift ? int(order.size()) - 1 : 1)) % int(order.size());
            setFocus(order[index], true);
            return true;
        }
        if (focus_ == Focus::Interval && (e.keyCode == KeyCode::UpArrow || e.keyCode == KeyCode::DownArrow)) {
            int value = integer(interval_.text).value_or(1) + (e.keyCode == KeyCode::UpArrow ? 1 : -1);
            interval_.setText(std::to_string(std::clamp(value, 1, 999)));
        } else if (focus_ == Focus::Prompt) {
            auto old = promptArea_.value();
            promptArea_.input(e, editTime());
            if (promptArea_.value() != old) error_.clear();
        } else if (auto* field = focusedField()) {
            auto old = field->text;
            field->handleKey(e, editTime());
            if (field->text != old) error_.clear();
        }
        return true;
    }
    if (e.type == E::PointerLeave) {
        if (editing_) deleteBtn_.input(e);
        cancelBtn_.input(e);
        doneBtn_.input(e);
        date_.input(e); timeField_.input(e);
        return true;
    }
    if (e.type == E::MouseMove) {
        if (editing_) deleteBtn_.input(e);
        cancelBtn_.input(e);
        doneBtn_.input(e);
        date_.input(e); timeField_.input(e);
        if (focus_ == Focus::Prompt) promptArea_.input(e, editTime());
        else if (auto* field = focusedField(); field && field->mouseSelecting) field->handleMouseDrag(e.x, editTime());
        return true;
    }
    if (e.type == E::MouseUp || e.type == E::Scroll) {
        if (e.type == E::MouseUp) {
            if (focus_ == Focus::Prompt) promptArea_.input(e, editTime());
            if (auto* field = focusedField()) field->handleMouseUp();
            const Vec2 mouse{e.x, e.y};
            const bool canSubmit = stage_ == Stage::Edit && !trim(promptArea_.value()).empty();
            cancelBtn_.config.onClick = [this] { dismiss(true); };
            cancelBtn_.setEnabled(true);
            doneBtn_.config.onClick = [this] { submit(); };
            doneBtn_.setEnabled(canSubmit);
            if (editing_ && deleteBtn_.input(e)) { pressed_ = PressTarget::None; return true; }
            if (cancelBtn_.input(e)) { pressed_ = PressTarget::None; return true; }
            if (canSubmit && doneBtn_.input(e)) { pressed_ = PressTarget::None; return true; }
            auto target = std::exchange(pressed_, PressTarget::None);
            if (target == PressTarget::Cancel && layout_.cancel.w && layout_.cancel.contains(mouse)) { dismiss(true); return true; }
            if (target == PressTarget::Done && canSubmit && layout_.done.w && layout_.done.contains(mouse)) { submit(); return true; }
            if (stage_ == Stage::Edit) {
                if (target == PressTarget::Edit && layout_.edit.w && layout_.edit.contains(mouse)) { expanded_ = true; return true; }
                if (target == PressTarget::At && layout_.at.w && layout_.at.contains(mouse)) { chooseOneOff(true); return true; }
                if (target == PressTarget::Every && layout_.every.w && layout_.every.contains(mouse)) { chooseOneOff(false); return true; }
            }
        } else if (layout_.prompt.contains({e.x, e.y})) {
            promptArea_.input(e, editTime());
        }
        if (focus_ == Focus::Date) date_.input(e);
        if (focus_ == Focus::Time) timeField_.input(e);
        return true;
    }
    if (e.type != E::MouseDown) return true;
    const Vec2 mouse{e.x, e.y};
    const bool canSubmit = stage_ == Stage::Edit && !trim(promptArea_.value()).empty();
    pressed_ = PressTarget::None;
    cancelBtn_.config.onClick = [this] { dismiss(true); };
    cancelBtn_.setEnabled(true);
    doneBtn_.config.onClick = [this] { submit(); };
    doneBtn_.setEnabled(canSubmit);
    if (editing_ && stage_ == Stage::Edit && !e.ctrl && deleteBtn_.input(e)) return true;
    if (layout_.cancel.w && layout_.cancel.contains(mouse)) { cancelBtn_.input(e); pressed_ = PressTarget::Cancel; return true; }
    if (canSubmit && layout_.done.w && layout_.done.contains(mouse)) { doneBtn_.input(e); pressed_ = PressTarget::Done; return true; }
    if (layout_.done.w && layout_.done.contains(mouse)) return true;
    if (stage_ != Stage::Edit) return sheet_.input(e);
    if (layout_.prompt.w && layout_.prompt.contains(mouse)) {
        setFocus(Focus::Prompt);
        promptArea_.input(e, editTime());
        return true;
    }
    auto fieldHit = [&](Rect r, Focus focus) {
        if (!r.w || !r.contains(mouse)) return false;
        setFocus(focus);
        if (auto* edit = focusedField()) edit->handleMouseDown(e.x, e.clickCount, e.shift, editTime());
        return true;
    };
    if (fieldHit(layout_.interval, Focus::Interval)) return true;
    if (layout_.date.w && layout_.date.contains(mouse)) {
        setFocus(Focus::Date);
        date_.input(e);
        return true;
    }
    if (layout_.time.w && layout_.time.contains(mouse)) {
        setFocus(Focus::Time);
        timeField_.input(e);
        return true;
    }
    setFocus(Focus::None);
    if (layout_.edit.w && layout_.edit.contains(mouse)) pressed_ = PressTarget::Edit;
    else if (layout_.at.w && layout_.at.contains(mouse)) pressed_ = PressTarget::At;
    else if (layout_.every.w && layout_.every.contains(mouse)) pressed_ = PressTarget::Every;
    else if (layout_.unit.w && layout_.unit.contains(mouse)) {
        openUnitMenu();
        unitPopup_.frame = layout_.unit;
        ElementContext popupCtx{};
        popupCtx.vpW = width_;
        popupCtx.vpH = height_;
        popupCtx.mouse = mouse;
        unitPopup_.input(e, popupCtx);
    } else sheet_.input(e);
    return true;
}

void NotifyPanel::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors&) {
    if (!sheet_.isRendered()) return;
    width_ = ctx.vpW; height_ = ctx.vpH;
    // NotifyMeView explicitly uses its light appearance, even in dark chrome.
    ElementContext light = ctx;
    light.darkMode = false;
    // Use the live app clock so ModalSheet's close animation continues advancing after dismiss().
    light.time = ctx.time;
    const float dt = lastDrawTime_ < 0.f ? 0.f : std::clamp(ctx.time - lastDrawTime_, 0.f, 1.f / 30.f);
    lastDrawTime_ = ctx.time;

    const bool expanded = expanded_;
    const bool showsTime = oneOff_ || usesTime(frequencyUnit_);
    const bool canSubmitNow = stage_ == Stage::Edit && !trim(promptArea_.value()).empty();
    const bool promptFocusedNow = focus_ == Focus::Prompt && stage_ == Stage::Edit;
    expandSpring_.target = expanded ? 1.f : 0.f;
    timeRowSpring_.target = showsTime ? 1.f : 0.f;
    modeThumbSpring_.target = oneOff_ ? 0.f : 1.f;
    if (ctx.reducedMotion) {
        expandSpring_.snap(expandSpring_.target);
        timeRowSpring_.snap(timeRowSpring_.target);
        modeThumbSpring_.snap(modeThumbSpring_.target);
    } else if (dt > 0.f) {
        expandSpring_.step(dt);
        timeRowSpring_.step(dt);
        modeThumbSpring_.step(dt);
    }
    if (dt > 0.f) {
        deleteBtn_.tick(dt, ctx.reducedMotion);
        cancelBtn_.tick(dt, ctx.reducedMotion);
        doneBtn_.tick(dt, ctx.reducedMotion);
    }
    auto stepEase = [&](float& val, float goal, float dur) {
        if (ctx.reducedMotion || dt <= 0.f || dur <= 0.f) { val = goal; return; }
        const float step = dt / dur;
        if (val < goal) val = std::min(goal, val + step);
        else if (val > goal) val = std::max(goal, val - step);
    };
    stepEase(promptFocusAnim_, promptFocusedNow ? 1.f : 0.f, 0.15f);
    stepEase(canSubmitAnim_, canSubmitNow ? 1.f : 0.f, 0.15f);
    stepEase(errorAnim_, error_.empty() ? 0.f : 1.f, error_.empty() ? 0.15f : 0.18f);
    stepEase(spinnerAnim_, stage_ == Stage::Analyzing ? 1.f : 0.f, stage_ == Stage::Analyzing ? 0.12f : 0.20f);
    stepEase(savedToastAnim_, stage_ == Stage::Saved ? 1.f : 0.f, 0.20f);
    animMoving_ = deleteBtn_.needsAnimation() || cancelBtn_.needsAnimation() || doneBtn_.needsAnimation() ||
                  (std::abs(promptFocusAnim_ - (promptFocusedNow ? 1.f : 0.f)) > 1e-3f) ||
                  (std::abs(canSubmitAnim_ - (canSubmitNow ? 1.f : 0.f)) > 1e-3f) ||
                  (std::abs(errorAnim_ - (error_.empty() ? 0.f : 1.f)) > 1e-3f) ||
                  (std::abs(spinnerAnim_ - (stage_ == Stage::Analyzing ? 1.f : 0.f)) > 1e-3f) ||
                  (std::abs(savedToastAnim_ - (stage_ == Stage::Saved ? 1.f : 0.f)) > 1e-3f);

    const float expT = clampf(expandSpring_.value, 0.f, 1.f);
    const float timeT = clampf(timeRowSpring_.value, 0.f, 1.f);
    const auto tc = makeThemeColors(false);
    const float textWidth = std::max(120.f, std::min(kPanelWidth, ctx.vpW - 16) - 64);
    const auto description = wrap(renderer, "Safari can let you know when a website updates the content you’re interested in.", textWidth, 15.5f, FontWeight::Medium);
    // Keep the outgoing lines and their space until the error fade ends.
    if (!error_.empty() || errorAnim_ <= .001f) displayedError_ = error_;
    const auto errors = wrap(renderer, displayedError_, textWidth - 8, 12.f, FontWeight::Regular);
    const auto summary = wrap(renderer, (readSchedule(false), schedule_.summary(now_)), textWidth - (expanded ? 0 : 31), 14, FontWeight::Regular, 3);
    const float rowsHeight = expT * (40.f + 40.f * timeT);
    const float extraError = errors.empty() ? 0.f : (8.f + 16.f * errors.size()) * errorAnim_;
    const float spinnerWidth = spinnerAnim_ > 0.01f ? 24.f : 0.f;
    const float promptHeight = 5.f + promptArea_.fitHeight(light, renderer, textWidth - 5.f - spinnerWidth);
    const float desiredHeight = 305.f + promptHeight + description.size() * 20.f + summary.size() * 18.f + rowsHeight + extraError;
    sheet_.size = {kPanelWidth, desiredHeight};
    sheet_.margin = std::max(8.f, std::min(52.f, (height_ - desiredHeight) / 2));
    sheet_.content = [&](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        layout_ = {};
        const auto ink = Vec4::rgba(0.13f, 0.13f, 0.13f, 1.f);
        const auto muted = Vec4::rgba(0.40f, 0.40f, 0.40f, 1.f);
        const auto descInk = Vec4::rgba(0.43f, 0.43f, 0.43f, 1.f);
        const auto blue = Vec4::rgba(0.00f, 0.46f, 0.96f, 1.f);
        const float x = r.x + 32, right = r.right() - 32, available = r.w - 64;
        auto rect = [&](Rect box, float radius, Vec4 fill, Vec4 border = {}, float stroke = 0.f) {
            dl.uiOverlayRects.push_back(makeRectCmd(c, box, radius, fill, border, stroke, {}, 0, 0, clip(r)));
        };
        auto text = [&](const std::string& value, float tx, float y, float size, FontWeight weight, Vec4 color, int align = 0) {
            putTextCmd(c, dl, value, tx, y, size, weight, color, align, 2, clip(r));
        };
        auto lines = [&](const std::vector<std::string>& values, float& y, float size, float stride, FontWeight weight,
                         Vec4 color, float ox = 0.f, float progress = 1.f) {
            // Reveal each line only as the sheet makes space for it.
            float rows = progress * values.size();
            for (const auto& value : values) {
                if (rows <= 0) break;
                const float visible = std::min(1.f, rows);
                auto tint = color;
                tint.w *= visible;
                text(value, x + ox, y + stride / 2, size, weight, tint);
                y += stride * visible;
                rows -= 1;
            }
        };
        rect(r, 36, Vec4::rgba(0.925f, 0.925f, 0.925f, 1.f), Vec4::rgba(0,0,0,.12f), .75f);
        dl.beginOverlayGroup(DrawList::OverlayLayer::Panel);
        const float shortage = std::max(0.f, desiredHeight - r.h);
        float y = r.y + 34.f - std::min(18.f, shortage);
        // A short window can cross either header threshold mid-spring. Reuse
        // the current height on reversal, and never borrow room from the footer.
        auto headerPart = [&](float& progress, bool show) {
            const float goal = show ? 1.f : 0.f;
            if (progress < 0.f) progress = goal;
            stepEase(progress, goal, .18f);
            animMoving_ |= progress != goal;
        };
        headerPart(badgeAnim_, shortage <= 18.f);
        headerPart(descriptionAnim_, shortage <= 103.f);
        const float descriptionH = 20.f * description.size();
        const float room = std::max(0.f, 85.f + descriptionH - std::max(0.f, shortage - 18.f));
        const float desc = std::min(descriptionAnim_, room / std::max(1.f, descriptionH));
        const float badgeH = std::clamp(room - desc * descriptionH, 0.f, 85.f * badgeAnim_);
        if (badgeH > 48.f) {
            const float opacity = (badgeH - 48.f) / 37.f;
            drawNotifyMeBellBadge(c, dl, {x, y - (1.f - opacity) * 16.f, 64, 64}, clip(r), true, opacity);
        }
        y += badgeH;
        text("Notify Me", x, y + 15, 24, FontWeight::Bold, ink); y += 36;
        lines(description, y, 15.5f, 20, FontWeight::Medium, descInk, 0.f, desc);
        y += 22;
        text("What should Safari look for?", x, y + 9, 15, FontWeight::Semibold, muted); y += 32;

        layout_.prompt = {x, y, available, promptHeight};
        if (promptFocusedNow) {
            rect(layout_.prompt, 20.f, {}, Vec4::rgba(0.51f, 0.70f, 1.f, 0.46f), 2.75f);
        }
        Rect innerPrompt = layout_.prompt.inset(2.5f);
        const Vec4 innerBorder = lerp4(Vec4::rgba(0.f, 0.f, 0.f, 0.13f),
                                       Vec4::rgba(0.44f, 0.61f, 0.87f, 0.33f), promptFocusAnim_);
        const Vec4 innerFill = lerp4(Vec4::hex(0xe7e7e7), Vec4::hex(0xfafafa), promptFocusAnim_);
        rect(innerPrompt, promptArea_.config.cornerRadius, innerFill, innerBorder, 0.95f);
        promptArea_.frame = {innerPrompt.x, innerPrompt.y,
                             innerPrompt.w - spinnerWidth, innerPrompt.h};
        promptArea_.setEnabled(stage_ == Stage::Edit);
        if (promptFocusedNow) promptArea_.focus();
        else promptArea_.blur();
        // The caret blink epoch must match the timestamps passed to TextArea::input.
        auto promptContext = c;
        promptContext.time = editTime();
        promptArea_.draw(promptContext, dl, renderer);
        if (spinnerAnim_ > 0.01f) {
            const float spinScale = lerpf(0.85f, 1.f, spinnerAnim_);
            const float cx = innerPrompt.right() - 18.f, cy = innerPrompt.center().y;
            const int head = int(std::floor(light.time * 10.f)) % 8;
            for (int i = 0; i < 8; ++i) {
                const float angle = float(i) * 0.78539816f;
                const int lag = (head - i + 8) % 8;
                const float spokeA = (0.18f + 0.62f * std::pow(1.f - float(lag) / 8.f, 1.8f)) * spinnerAnim_;
                const float r0 = 3.2f * spinScale, r1 = 6.2f * spinScale;
                const float mx = cx + std::cos(angle) * (r0 + r1) * 0.5f;
                const float my = cy + std::sin(angle) * (r0 + r1) * 0.5f;
                const float w = (std::abs(std::cos(angle)) > 0.5f ? 3.2f : 1.7f) * spinScale;
                const float h = (std::abs(std::sin(angle)) > 0.5f ? 3.2f : 1.7f) * spinScale;
                rect({mx - w * 0.5f, my - h * 0.5f, w, h}, std::min(w, h) * 0.5f,
                     Vec4::rgba(0.20f, 0.20f, 0.22f, spokeA));
            }
        }
        y += layout_.prompt.h;
        if (!errors.empty()) {
            y += 8.f * errorAnim_;
            lines(errors, y, 12.f, 16.f, FontWeight::Regular,
                  Vec4::rgba(0.54f, 0.19f, 0.19f, errorAnim_), 4.f, errorAnim_);
        }
        y += 18;
        auto drawPicker = [&](DatePicker& picker, Rect frame, float alpha) {
            rect(frame, 7, Vec4::rgba(0,0,0,.055f * alpha));
            const auto first = dl.texts.size();
            picker.draw(c, dl, renderer, frame, true);
            for (size_t i = first; i < dl.texts.size(); ++i) dl.texts[i].color.w *= alpha;
        };
        // Keep the summary on the existing spring. Reveal the two controls
        // in sequence so full-size pickers never overlap it or one another.
        const float rowTop = y;
        auto rowOpacity = [&](float start) { return clampf((rowsHeight - start - 20.f) / 20.f, 0.f, 1.f); };
        if (const float a = rowOpacity(0); a > 0.f) {
            y = rowTop - (1.f - a) * 6.f;
            const Vec4 pillFill = Vec4::rgba(0.f, 0.f, 0.f, 0.055f * a);
            const Vec4 pillInk = Vec4::rgba(0.22f, 0.22f, 0.22f, a);
            const Vec4 rowInk = Vec4::rgba(0.13f, 0.13f, 0.13f, a);
            const Vec4 rowMuted = Vec4::rgba(0.42f, 0.42f, 0.42f, a);

            text(oneOff_ ? "Date" : "Frequency", x, y + 13, 14, FontWeight::Regular, rowInk);
            constexpr float kSegW = 83.f;
            constexpr float kIntervalW = 38.f;
            constexpr float kGap = 6.f;
            const char* unitLabel = integer(interval_.text).value_or(1) == 1
                ? kUnitsSingular[int(frequencyUnit_)]
                : kUnitsPlural[int(frequencyUnit_)];
            const float unitTextW = renderer.measureTextWidth(unitLabel, 13.5f, FontWeight::Regular);
            const float unitW = std::ceil(std::max(64.f, 10.f + unitTextW + 6.f + 10.f + 10.f));
            const float controlsWidth = oneOff_ ? 220.f : (kSegW + kGap + kIntervalW + kGap + unitW);
            const float left = right - controlsWidth;

            Rect segment{left, y, kSegW, kControlHeight};
            layout_.at = {segment.x + 2, y + 2, 33, 22};
            layout_.every = {segment.x + 35, y + 2, 46, 22};
            rect(segment, 7, pillFill);
            // Smooth spring-animated sliding thumb (Swift matchedGeometryEffect id: "mode")
            const float mt = clampf(modeThumbSpring_.value, 0.f, 1.f);
            const Rect activeSeg{lerpf(layout_.at.x, layout_.every.x, mt), y + 2,
                                 lerpf(layout_.at.w, layout_.every.w, mt), 22};
            dl.uiOverlayRects.push_back(makeRectCmd(c, activeSeg, 5, Vec4::rgba(1.f, 1.f, 1.f, a), {}, 0,
                Vec4::rgba(0.f, 0.f, 0.f, 0.12f * a), 1.f, 0.5f, clip(r)));
            text("At", layout_.at.center().x, y + 13, 13.5f, oneOff_ ? FontWeight::Medium : FontWeight::Regular,
                 lerp4(rowInk, rowMuted, mt), 1);
            text("Every", layout_.every.center().x, y + 13, 13.5f, oneOff_ ? FontWeight::Regular : FontWeight::Medium,
                 lerp4(rowMuted, rowInk, mt), 1);
            if (oneOff_) {
                layout_.date = {segment.right() + kGap, y, right - (segment.right() + kGap), kControlHeight};
                drawPicker(date_, layout_.date, a);
            } else {
                layout_.interval = {segment.right() + kGap, y, kIntervalW, kControlHeight};
                layout_.unit = {layout_.interval.right() + kGap, y, unitW, kControlHeight};

                // Interval pill: flat NotifyMePill matching Swift (no glass bezel)
                TextFieldConfig intervalPill;
                intervalPill.useGlassSurface = false;
                intervalPill.showClearButton = false;
                intervalPill.padX = 4.f;
                intervalPill.fontSize = 13.5f;
                intervalPill.fontWeight = FontWeight::Regular;
                intervalPill.textColor = pillInk;
                intervalPill.placeholderColor = Vec4::rgba(0.45f, 0.45f, 0.45f, a);
                intervalPill.fillColor = pillFill;
                intervalPill.borderColor = Vec4::rgba(0.f, 0.f, 0.f, 0.f);
                intervalPill.focusBorderColor = Vec4::rgba(0.42f, 0.66f, 0.96f, 0.85f * a);
                intervalPill.borderWidth = 0.f;
                intervalPill.focusBorderWidth = 1.f;
                drawTextField(c, dl, renderer, tc, layout_.interval, interval_, "1", focus_ == Focus::Interval,
                              clip(r), -1, 7, -1, -1, 1, true, "", &intervalPill);

                // Frequency unit dropdown: flat NotifyMePill matching NotifyMeView.swift
                if (!unitPopup_.isOpen()) openUnitMenu();
                unitPopup_.frame = layout_.unit;
                const bool unitHover = layout_.unit.contains(c.mouse);
                rect(layout_.unit, 7.f, Vec4::rgba(0.f, 0.f, 0.f, (unitHover ? 0.085f : 0.055f) * a));
                text(unitLabel, layout_.unit.x + 10.f, layout_.unit.center().y, 13.5f, FontWeight::Regular, pillInk);
                text("sf:chevron.up.chevron.down", layout_.unit.right() - 12.f, layout_.unit.center().y,
                     9.f, FontWeight::Semibold, rowMuted, 1);
            }
            if (const float ta = rowOpacity(40.f); ta > 0.f) {
                const float timeY = rowTop + 40.f - (1.f - ta) * 6.f;
                text("Time", x, timeY + 13, 14, FontWeight::Regular, Vec4::rgba(0.13f, 0.13f, 0.13f, ta));
                float pickerWidth = timeField_.measureIntrinsicSize(renderer).x;
                layout_.time = {right - pickerWidth, timeY, pickerWidth, kControlHeight};
                drawPicker(timeField_, layout_.time, ta);
            }
        }
        y = rowTop + rowsHeight;
        const float summaryStartY = y;
        lines(summary, y, 14, 18, FontWeight::Regular, lerp4(muted, Vec4::rgba(0.42f, 0.42f, 0.42f, 1.f), expT));
        if (!expanded && expT < 0.5f) {
            float lastW = summary.empty() ? 0.f : renderer.measureTextWidth(summary.back(), 14, FontWeight::Regular);
            float editX = std::min(right - 29.f, x + lastW + 7.f);
            float editY = summary.empty() ? summaryStartY : (y - 18.f);
            layout_.edit = {editX, editY, 29, 18};
            text("Edit", layout_.edit.x, layout_.edit.y + 9, 14, FontWeight::Medium,
                 Vec4::rgba(blue.x, blue.y, blue.z, 1.f - expT * 2.f));
        }
        const float footerY = std::max(y + 26, r.bottom() - 50);
        if (savedToastAnim_ > 0.01f) {
            const auto savedInk = Vec4::rgba(0.30f, 0.30f, 0.30f, savedToastAnim_);
            text("sf:checkmark.circle.fill", r.right() - 144, footerY + 14, 14, FontWeight::Medium, savedInk, 1);
            text("Alert scheduled", r.right() - 130, footerY + 14, 13.5f, FontWeight::Medium, savedInk);
        }
        if (savedToastAnim_ < 0.99f) {
            const float btnA = 1.f - savedToastAnim_;
            layout_.done = {r.right() - 94, footerY, 72, 28};
            layout_.cancel = {layout_.done.x - 80, footerY, 72, 28};
            if (cancelBtn_.config.label != "Cancel") {
                configureGlassCapsuleButton(cancelBtn_, "Cancel", false, 28.f);
                cancelBtn_.config.fontWeight = FontWeight::Medium;
            }
            cancelBtn_.frame = layout_.cancel;
            cancelBtn_.setEnabled(true);
            if (doneBtn_.config.label != "Done" || doneBtn_.emphasized != canSubmitNow) {
                configureGlassCapsuleButton(doneBtn_, "Done", canSubmitNow, 28.f);
                doneBtn_.config.fontWeight = FontWeight::Medium;
            }
            doneBtn_.frame = layout_.done;
            doneBtn_.setEnabled(canSubmitNow);
            const size_t g0 = dl.glassOverlay.size(), t0 = dl.texts.size();
            if (editing_) {
                deleteBtn_.frame = {r.x + 22, footerY, 72, 28};
                deleteBtn_.setEnabled(stage_ == Stage::Edit);
                deleteBtn_.draw(c, dl);
            }
            cancelBtn_.draw(c, dl);
            doneBtn_.draw(c, dl);
            if (btnA < 0.999f) {
                for (size_t i = g0; i < dl.glassOverlay.size(); ++i)
                    dl.glassOverlay[i].transparency = 1.f - (1.f - dl.glassOverlay[i].transparency) * btnA;
                for (size_t i = t0; i < dl.texts.size(); ++i)
                    dl.texts[i].color.w *= btnA;
            }
        }
    };
    sheet_.draw(light, out);
    sheet_.content = {};
    if (unitPopup_.isOpen()) unitPopup_.draw(light, out, &renderer);
    if (methodAlert_.isRendered()) methodAlert_.draw(ctx, out, renderer);
}

} // namespace safarium
