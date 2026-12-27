#pragma once

#include "context_menu.hpp"
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace safarium {

struct WebsiteDataRecord {
    std::string domain;
    int cookieCount = 0;
    bool hasCookies = false;
    bool hasCache = false;
    std::string detailSummary() const;
    bool operator==(const WebsiteDataRecord&) const = default;
};

class WebsiteDataModel {
public:
    using Records = std::vector<WebsiteDataRecord>;
    using FetchCompletion = std::function<void(Records)>;
    using RemoveCompletion = std::function<void(bool)>;
    std::function<void(FetchCompletion)> fetchRecords;
    std::function<void(const std::vector<std::string>&, RemoveCompletion)> removeDomains;
    std::function<void(RemoveCompletion)> removeAll;

    WebsiteDataModel();
    WebsiteDataModel(const WebsiteDataModel&) = delete;
    WebsiteDataModel& operator=(const WebsiteDataModel&) = delete;
    void reloadRecords();
    void setSearchQuery(std::string query);
    const std::string& searchQuery() const;
    const Records& allRecords() const;
    const Records& displayedRecords() const;
    const std::string& error() const;
    std::vector<std::string> selectedDomains() const;
    bool selected(size_t row) const;
    void selectRow(size_t row, bool toggle = false, bool range = false);
    void clearSelection();
    void selectAll();
    void setSelectedDomains(const std::vector<std::string>& domains);
    bool isLoading() const;
    bool isRemoving() const;
    bool canRemoveSelected() const;
    bool canRemoveAll() const;
    bool removeSelectedRecords();
    bool removeAllRecords();
    std::string emptyState() const;

protected:
    void resetRecords();

private:
    struct State;
    std::shared_ptr<State> state_;
    static void filter(State&);
    bool beginRemoval(bool all);
};

class WebsiteDataSheet : public WebsiteDataModel {
public:
    void open();
    void dismiss();
    bool isOpen() const { return sheet_.isOpen(); }
    bool animating() const { return sheet_.animating(); }
    void tick(float dt);
    bool input(const lg::InputEvent&);
    void draw(const lg::ElementContext&, lg::DrawList&, lg::Renderer&, const lg::ThemeColors&);

private:
    lg::ModalSheet sheet_;
    lg::TextEditState search_;
    lg::Rect searchRect_, clearRect_, listRect_;
    lg::GlassButton removeBtn_, removeAllBtn_, doneBtn_;
    bool searchFocused_ = true;
    bool clearPressed_ = false;
    lg::TableView table_;
    Records tableRecords_;
    float time_ = 0;
    void syncSearch();
    void syncTable();
};

} // namespace safarium
