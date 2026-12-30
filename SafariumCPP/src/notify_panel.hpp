#pragma once
#include "glass_button_style.hpp"
#include "prompt_field.hpp"
#include "square_segmented_control.hpp"

#include "context_menu.hpp"
#include "browsing_stores.hpp"
#include "notify_plan.hpp"
#include "site_permission.hpp"

namespace safarium {

// An in-window Notify Me sheet. All timestamps passed to the panel are Unix seconds.
class NotifyPanel {
public:
    void open(std::string url, NotifyMeStore& store, double now);
    void openEditing(const NotifyMeTask& task, NotifyMeStore& store, double now);
    bool isOpen() const { return sheet_.isOpen(); }
    bool isAnimating() const {
        if (!sheet_.isRendered() && !methodAlert_.isRendered()) return false;
        return methodAlert_.isAnimating() || sheet_.animating() || expandSpring_.moving() || timeRowSpring_.moving() ||
               modeSeg_.moving() || animMoving_ || glassPress_.animating() ||
               deleteBtn_.needsAnimation() || cancelBtn_.needsAnimation() || doneBtn_.needsAnimation() ||
               (sheet_.isOpen() && (stage_ == Stage::Analyzing || stage_ == Stage::Saved));
    }
    bool input(const lg::InputEvent&, double now);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&);
    void tick(double now);
    void dismiss(bool notifyClosed = false);

    const std::string& url() const { return url_; }
    enum class Method { Local, AI };
    void offerMethods(std::string localRule, std::string provider, std::function<void(Method)> choose);
    uint64_t analysisGeneration() const { return generation_; }
    std::function<void(std::string)> onAnalyze;
    std::function<void(const NotifyMeTask&)> onSaved;
    std::function<void()> onDismiss;
    void resolve(const NotifyPlan&, const NotifyTarget&, const NotifySample&);
    void resolveError(std::string message);
    void resolveReview(uint64_t generation,std::string summary,NotifyAIDestination,std::vector<std::string> evidence);
    void resolve(uint64_t generation, const NotifyPlan&, const NotifyTarget&, const NotifySample&);
    void resolveError(uint64_t generation, std::string message);

private:
    GlassPress glassPress_;
    enum class Stage { Edit, Analyzing, Choosing, Saved };
    SitePermissionDialog methodAlert_;
    enum class Focus { None, Prompt, Interval, Date, Time };
    enum class PressTarget { None, Cancel, Done, Edit };
    struct Layout {
        lg::Rect prompt, edit, segment, at, every, interval, unit, date, time, cancel, done;
    } layout_;
    lg::ModalSheet sheet_;
    lg::PopUpButton unitPopup_;
    PromptField promptArea_;
    lg::GlassButton deleteBtn_{}, cancelBtn_{}, doneBtn_{};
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
    bool animMoving_ = false;
    lg::Spring1D expandSpring_{0.f, 0.28f, 0.86f};
    lg::Spring1D timeRowSpring_{1.f, 0.28f, 0.86f};
    SquareSegmentedControl modeSeg_{};
    float promptFocusAnim_ = 0.f;
    float canSubmitAnim_ = 0.f;
    float errorAnim_ = 0.f;
    float badgeAnim_ = -1.f, descriptionAnim_ = -1.f;
    float spinnerAnim_ = 0.f;
    float savedToastAnim_ = 0.f;
    float lastDrawTime_ = -1.f;
    uint64_t generation_ = 0;
    double now_ = 0, openedAt_ = 0, savedAt_ = 0;
    float width_ = 0, height_ = 0;
    std::string url_, error_, displayedError_, submittedPrompt_;

    void submit();
    bool validateReminder();
    void deleteReminder();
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
