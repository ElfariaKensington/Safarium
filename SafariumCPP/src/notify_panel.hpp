#pragma once
#include "glass_button_style.hpp"

#include "context_menu.hpp"
#include "browsing_stores.hpp"
#include "notify_plan.hpp"

namespace safarium {

// An in-window Notify Me sheet. All timestamps passed to the panel are Unix seconds.
class NotifyPanel {
public:
    void open(std::string url, NotifyMeStore& store, double now);
    void openEditing(const NotifyMeTask& task, NotifyMeStore& store, double now);
    bool isOpen() const { return sheet_.isOpen(); }
    bool input(const lg::InputEvent&, double now);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&);
    void tick(double now);
    void dismiss();

    const std::string& url() const { return url_; }
    uint64_t analysisGeneration() const { return generation_; }
    std::function<void(std::string)> onAnalyze;
    std::function<void(const NotifyMeTask&)> onSaved;
    void resolve(const NotifyPlan&, const NotifyTarget&, const NotifySample&);
    void resolveError(std::string message);
    void resolveReview(uint64_t generation,std::string summary,NotifyAIDestination,std::vector<std::string> evidence);
    void resolve(uint64_t generation, const NotifyPlan&, const NotifyTarget&, const NotifySample&);
    void resolveError(uint64_t generation, std::string message);

private:
    GlassPress glassPress_;
    enum class Stage { Edit, Analyzing, Saved };
    enum class Focus { None, Prompt, Interval, Date, Time };
    enum class PressTarget { None, Cancel, Done, Edit, At, Every };
    struct Layout {
        lg::Rect prompt, edit, at, every, interval, unit, date, time, cancel, done;
    } layout_;
    lg::ModalSheet sheet_;
    lg::ContextMenu unitMenu_;
    lg::TextArea promptArea_;
    lg::TextEditState interval_;
    lg::DatePicker date_{lg::DatePickerElements::YearMonthDay};
    lg::DatePicker timeField_{lg::DatePickerElements::HourMinute};
    NotifyMeStore* store_ = nullptr;
    std::optional<NotifyMeTask> editing_;
    NotifySchedule schedule_;
    NotifyFrequency frequencyUnit_ = NotifyFrequency::days;
    Stage stage_ = Stage::Edit;
    Focus focus_ = Focus::None;
    PressTarget pressed_ = PressTarget::None;
    bool expanded_ = false, oneOff_ = false;
    uint64_t generation_ = 0;
    double now_ = 0, openedAt_ = 0, savedAt_ = 0;
    float width_ = 0, height_ = 0;
    std::string url_, error_, submittedPrompt_;

    void submit();
    void saveResolved(NotifyMeTask task);
    void setFocus(Focus, bool selectAll = false);
    lg::TextEditState* focusedField();
    void synchronizeScheduleFields();
    bool readSchedule(bool reportError);
    void chooseOneOff(bool);
    void openUnitMenu();
    float editTime() const;
};

} // namespace safarium
