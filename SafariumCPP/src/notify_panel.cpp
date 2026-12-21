#include "notify_panel.hpp"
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
    error_.clear(); submittedPrompt_.clear();
    prompt_ = TextEditState{};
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
    prompt_.setText(task.prompt);
    schedule_ = task.schedule;
    frequencyUnit_ = task.schedule.unit;
    oneOff_ = task.schedule.isOneOff();
    synchronizeScheduleFields();
}

void NotifyPanel::dismiss() {
    ++generation_;
    unitMenu_.close();
    sheet_.dismiss();
    store_ = nullptr;
    focus_ = Focus::None;
    editing_.reset();
    url_.clear();
}

void NotifyPanel::tick(double now) {
    if (!isOpen()) return;
    unitMenu_.tick(float(std::clamp(now - now_, 0., .05)));
    now_ = now;
    if (stage_ == Stage::Saved && now - savedAt_ >= 1.8) dismiss();
}

float NotifyPanel::editTime() const { return float(std::max(0., now_ - openedAt_)); }
TextEditState* NotifyPanel::focusedField() {
    switch (focus_) {
    case Focus::Prompt: return &prompt_;
    case Focus::Interval: return &interval_;
    default: return nullptr;
    }
}

void NotifyPanel::setFocus(Focus focus, bool selectAll) {
    if (focus_ == Focus::Interval && focus != focus_) interval_.setText(std::to_string(std::clamp(integer(interval_.text).value_or(1), 1, 999)));
    if (auto* field = focusedField()) field->handleMouseUp();
    focus_ = focus;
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
    std::vector<ContextMenu::Item> options;
    const int interval = integer(interval_.text).value_or(1);
    for (int i = 0; i < 5; ++i) options.push_back({interval == 1 ? kUnitsSingular[i] : kUnitsPlural[i], i + 1});
    unitMenu_.open({layout_.unit.x, layout_.unit.bottom()}, std::move(options), width_, height_, false, 113);
}

void NotifyPanel::submit() {
    if (stage_ != Stage::Edit || !store_) return;
    auto prompt = trim(prompt_.text);
    if (prompt.empty()) return;
    error_.clear();
    setFocus(Focus::None);
    if (!readSchedule(true)) return;
    submittedPrompt_ = std::move(prompt);
    if (editing_ && editing_->prompt == submittedPrompt_ && editing_->isValid() && !editing_->aiDestination) {
        auto task = *editing_;
        task.schedule = schedule_;
        saveResolved(std::move(task));
        return;
    }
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
    if (!store_) return;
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
    tick(now);
    if (!isOpen()) return false;
    using E = InputEvent;
    if (unitMenu_.isOpen()) {
        int id = unitMenu_.input(e);
        if (id >= 1 && id <= 5) {
            frequencyUnit_ = static_cast<NotifyFrequency>(id - 1);
            error_.clear();
            readSchedule(false);
        }
        return true;
    }
    if (e.type == E::FocusLost || e.type == E::Cancel) {
        pressed_ = PressTarget::None;
        if (auto* field = focusedField()) field->handleMouseUp();
        date_.input(e); timeField_.input(e);
        return false;
    }
    if (e.type == E::KeyDown) {
        if (e.keyCode == KeyCode::Escape) { dismiss(); return true; }
        if (e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter) { submit(); return true; }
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
        } else if (auto* field = focusedField()) {
            auto old = field->text;
            field->handleKey(e, editTime());
            if (field->text != old) error_.clear();
        }
        return true;
    }
    if (e.type == E::MouseMove) {
        date_.input(e); timeField_.input(e);
        if (auto* field = focusedField(); field && field->mouseSelecting) field->handleMouseDrag(e.x, editTime());
        return true;
    }
    if (e.type == E::MouseUp || e.type == E::Scroll) {
        if (e.type == E::MouseUp) {
            if (auto* field = focusedField()) field->handleMouseUp();
            const Vec2 mouse{e.x, e.y};
            auto target = std::exchange(pressed_, PressTarget::None);
            if (target == PressTarget::Cancel && layout_.cancel.w && layout_.cancel.contains(mouse)) { dismiss(); return true; }
            if (target == PressTarget::Done && layout_.done.w && layout_.done.contains(mouse)) { submit(); return true; }
            if (stage_ == Stage::Edit) {
                if (target == PressTarget::Edit && layout_.edit.w && layout_.edit.contains(mouse)) { expanded_ = true; return true; }
                if (target == PressTarget::At && layout_.at.w && layout_.at.contains(mouse)) { chooseOneOff(true); return true; }
                if (target == PressTarget::Every && layout_.every.w && layout_.every.contains(mouse)) { chooseOneOff(false); return true; }
            }
        }
        if (focus_ == Focus::Date) date_.input(e);
        if (focus_ == Focus::Time) timeField_.input(e);
        return true;
    }
    if (e.type != E::MouseDown) return true;
    const Vec2 mouse{e.x, e.y};
    pressed_ = PressTarget::None;
    if (layout_.cancel.w && layout_.cancel.contains(mouse)) { pressed_ = PressTarget::Cancel; return true; }
    if (layout_.done.w && layout_.done.contains(mouse)) { pressed_ = PressTarget::Done; return true; }
    if (stage_ != Stage::Edit) return true;
    auto fieldHit = [&](Rect r, Focus focus) {
        if (!r.w || !r.contains(mouse)) return false;
        setFocus(focus);
        if (auto* edit = focusedField()) edit->handleMouseDown(e.x, e.clickCount, e.shift, editTime());
        return true;
    };
    if (fieldHit(layout_.prompt, Focus::Prompt) || fieldHit(layout_.interval, Focus::Interval)) return true;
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
    else if (layout_.unit.w && layout_.unit.contains(mouse)) openUnitMenu();
    return true;
}

void NotifyPanel::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors&) {
    if (!sheet_.isRendered()) return;
    width_ = ctx.vpW; height_ = ctx.vpH;
    // NotifyMeView explicitly uses its light appearance, even in dark chrome.
    ElementContext light = ctx;
    light.darkMode = false;
    light.time = editTime();
    const auto tc = makeThemeColors(false);
    const float textWidth = std::max(120.f, std::min(kPanelWidth, ctx.vpW - 16) - 64);
    const auto description = wrap(renderer, "Safari can let you know when a website updates the content you’re interested in.", textWidth, 15.5f, FontWeight::Medium);
    const auto errors = wrap(renderer, error_, textWidth - 8, 13, FontWeight::Regular);
    const auto summary = wrap(renderer, (readSchedule(false), schedule_.summary(now_)), textWidth - (expanded_ ? 0 : 31), 14, FontWeight::Regular, 3);
    const bool expanded = expanded_;
    const bool showsTime = oneOff_ || usesTime(frequencyUnit_);
    const float rowsHeight = expanded ? (showsTime ? 80.f : 40.f) : 0.f;
    const float extraError = errors.empty() ? 0 : 8 + 17 * errors.size();
    const float desiredHeight = 346.f + description.size() * 20 + summary.size() * 18 + rowsHeight + extraError;
    sheet_.size = {kPanelWidth, desiredHeight};
    sheet_.margin = std::max(8.f, std::min(52.f, (height_ - desiredHeight) / 2));
    sheet_.content = [&](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        layout_ = {};
        const auto ink = Vec4::hex(0x212121), muted = Vec4::hex(0x666666), blue = Vec4::hex(0x007af5);
        const float x = r.x + 32, right = r.right() - 32, available = r.w - 64;
        auto rect = [&](Rect box, float radius, Vec4 fill, Vec4 border = {}, float stroke = 0.f) {
            dl.uiOverlayRects.push_back(makeRectCmd(c, box, radius, fill, border, stroke, {}, 0, 0, clip(r)));
        };
        auto text = [&](const std::string& value, float tx, float y, float size, FontWeight weight, Vec4 color, int align = 0) {
            putTextCmd(c, dl, value, tx, y, size, weight, color, align, 2, clip(r));
        };
        auto lines = [&](const std::vector<std::string>& values, float& y, float size, float stride, FontWeight weight, Vec4 color) {
            for (const auto& value : values) { text(value, x, y + stride / 2, size, weight, color); y += stride; }
        };
        rect(r, 36, Vec4::hex(0xececec), Vec4::rgba(0,0,0,.12f), .75f);
        float y = r.y + 34;
        Rect badge{x, y, 64, 64};
        rect(badge, 16, Vec4::rgba(0,0,0,.02f), Vec4::rgba(0,0,0,.075f), .85f);
        // Match NotifyMeBellBadge's 4-stop gradient across the bell glyph via horizontal clip bands.
        const std::pair<float, Vec4> bellStops[4] = {
            {0.00f, Vec4::rgba(.14f, .16f, .21f, 1.f)},
            {0.34f, Vec4::rgba(.26f, .43f, .65f, 1.f)},
            {0.64f, Vec4::rgba(.70f, .42f, .44f, 1.f)},
            {0.84f, Vec4::rgba(.55f, .71f, .53f, 1.f)},
        };
        for (int b = 0; b < 4; ++b) {
            float y0 = badge.y + badge.h * bellStops[b].first;
            float y1 = badge.y + badge.h * (b + 1 < 4 ? bellStops[b + 1].first : 1.f);
            putTextCmd(c, dl, "sf:bell", badge.center().x, badge.center().y, 38, FontWeight::Regular,
                       bellStops[b].second, 1, 2, {badge.x, y0, badge.w, y1 - y0});
        }
        y += 85;
        text("Notify Me", x, y + 15, 24, FontWeight::Bold, ink); y += 36;
        lines(description, y, 15.5f, 20, FontWeight::Medium, Vec4::hex(0x6d6d6d));
        y += 22;
        text("What should Safari look for?", x, y+9, 15, FontWeight::Semibold, muted); y += 32;
        layout_.prompt = {x, y, available, 43};
        const bool promptFocused = focus_ == Focus::Prompt && stage_ == Stage::Edit;
        Rect innerPrompt = layout_.prompt.inset(2.5f);
        TextFieldConfig field;
        field.useGlassSurface = true; field.showClearButton = false;
        field.fontSize = 14; field.fontWeight = FontWeight::Regular; field.padX = 16;
        field.textColor = ink; field.placeholderColor = Vec4::hex(0x737373);
        if (stage_ == Stage::Analyzing) field.trailingInset = 26;
        drawTextField(c, dl, renderer, tc, innerPrompt, prompt_, "Describe a change…", promptFocused,
                      clip(r), -1, 19.f, -1, -1, 1, true, "", &field);
        if (stage_ == Stage::Analyzing) {
            const float cx = innerPrompt.right() - 18, cy = innerPrompt.center().y;
            for (int i = 0; i < 8; ++i) {
                float angle = i * 0.785398f + light.time * 6;
                rect({cx + std::cos(angle)*6-1, cy + std::sin(angle)*6-1, 2, 2}, 1, Vec4::rgba(.25f,.25f,.25f,.25f+i*.09f));
            }
        }
        y += 43;
        if (!errors.empty()) { y += 8; lines(errors, y, 13, 17, FontWeight::Regular, tc.destructiveRed); }
        y += 18;
        TextFieldConfig pill = field;
        pill.padX = 4; pill.fontSize = 13.5f;
        auto drawPicker = [&](DatePicker& picker, Rect frame) {
            rect(frame, 7, Vec4::rgba(0,0,0,.055f));
            picker.draw(c, dl, renderer, frame, true);
        };
        if (expanded) {
            text(oneOff_ ? "Date" : "Frequency", x, y + 13, 14, FontWeight::Regular, ink);
            float controlsWidth = oneOff_ ? 220.f : 213.f;
            float left = right - controlsWidth;
            Rect segment{left, y, 83, kControlHeight};
            layout_.at = {segment.x + 2, y + 2, 33, 22};
            layout_.every = {segment.x + 35, y + 2, 46, 22};
            rect(segment, 7, Vec4::rgba(0,0,0,.055f));
            rect(oneOff_ ? layout_.at : layout_.every, 5, Vec4::hex(0xffffff));
            text("At", layout_.at.center().x, y+13, 13.5f, oneOff_ ? FontWeight::Medium : FontWeight::Regular, oneOff_ ? ink : muted, 1);
            text("Every", layout_.every.center().x, y+13, 13.5f, oneOff_ ? FontWeight::Regular : FontWeight::Medium, oneOff_ ? muted : ink, 1);
            if (oneOff_) {
                layout_.date = {segment.right() + 6, y, right-(segment.right()+6), kControlHeight};
                drawPicker(date_, layout_.date);
            } else {
                layout_.interval = {segment.right() + 6, y, 38, kControlHeight};
                layout_.unit = {layout_.interval.right()+6, y, right-(layout_.interval.right()+6), kControlHeight};
                drawTextField(c, dl, renderer, tc, layout_.interval, interval_, "1", focus_ == Focus::Interval, clip(r), -1, 7, -1, -1, 1, true, "", &pill);
                const char* label = integer(interval_.text).value_or(1) == 1 ? kUnitsSingular[int(frequencyUnit_)] : kUnitsPlural[int(frequencyUnit_)];
                drawPopUpButton(c, dl, tc, layout_.unit, label, false, clip(r), nullptr, {},
                                "sf:chevron.up.chevron.down", true);
            }
            y += 40;
            if (showsTime) {
                text("Time", x, y+13, 14, FontWeight::Regular, ink);
                float pickerWidth = std::max(90.f, timeField_.measureIntrinsicSize(renderer).x);
                layout_.time = {right-pickerWidth, y, pickerWidth, kControlHeight};
                drawPicker(timeField_, layout_.time);
                y += 40;
            }
        }
        const float summaryStartY = y;
        lines(summary, y, 14, 18, FontWeight::Regular, muted);
        if (!expanded) {
            float lastW = summary.empty() ? 0.f : renderer.measureTextWidth(summary.back(), 14, FontWeight::Regular);
            float editX = std::min(right - 29.f, x + lastW + 7.f);
            float editY = summary.empty() ? summaryStartY : (y - 18.f);
            layout_.edit = {editX, editY, 29, 18};
            text("Edit", layout_.edit.x, layout_.edit.y + 9, 14, FontWeight::Medium, blue);
        }
        const float footerY = std::max(y + 26, r.bottom() - 50);
        if (stage_ == Stage::Saved) {
            const auto savedInk = Vec4::hex(0x4d4d4d);
            text("sf:checkmark.circle.fill", r.right()-144, footerY+14, 14, FontWeight::Medium, savedInk, 1);
            text("Alert scheduled", r.right()-130, footerY+14, 13.5f, FontWeight::Medium, savedInk);
        } else {
            layout_.done = {r.right()-94, footerY, 72, 28};
            layout_.cancel = {layout_.done.x-80, footerY, 72, 28};
            const bool enabled = stage_ == Stage::Edit && !trim(prompt_.text).empty();
            const bool cancelPressed = pressed_ == PressTarget::Cancel && layout_.cancel.contains(c.mouse);
            const bool donePressed = enabled && pressed_ == PressTarget::Done && layout_.done.contains(c.mouse);
            rect(layout_.cancel, 14, cancelPressed ? Vec4::rgba(0,0,0,.17f) : layout_.cancel.contains(c.mouse) ? Vec4::rgba(0,0,0,.11f) : Vec4::rgba(0,0,0,.075f));
            rect(layout_.done, 14, donePressed ? Vec4::hex(0x0062cc) : enabled ? Vec4::hex(0x007aff) : Vec4::rgba(0,0,0,.032f));
            text("Cancel", layout_.cancel.center().x, footerY+14, 13.5f, FontWeight::Medium, ink, 1);
            text("Done", layout_.done.center().x, footerY+14, 13.5f, FontWeight::Medium,
                 enabled ? Vec4::hex(0xffffff) : Vec4::rgba(0,0,0,.24f), 1);
        }
    };
    sheet_.draw(light, out);
    sheet_.content = {};
    if (unitMenu_.isOpen()) unitMenu_.draw(light, out, &renderer);
}

} // namespace safarium
