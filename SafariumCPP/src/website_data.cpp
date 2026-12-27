#include "website_data.hpp"
#include "settings_ui_state.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <optional>
#include <set>

namespace safarium {
using namespace lg;
namespace {

std::string lower(std::string value) {
    for (auto& c : value) c = char(std::tolower(static_cast<unsigned char>(c)));
    return value;
}
std::string normalizedQuery(const std::string& raw) {
    const auto first = raw.find_first_not_of(" \t\r\n\f\v");
    return first == std::string::npos ? "" : lower(raw.substr(first, raw.find_last_not_of(" \t\r\n\f\v") - first + 1));
}
Vec4 clip(Rect r) { return {r.x, r.y, r.w, r.h}; }
bool contains(Rect r, Vec2 p) { return r.w > 0 && r.h > 0 && r.contains(p); }
constexpr float kRowHeight = 36;

std::string middleEllipsis(Renderer& renderer, const std::string& label, float width) {
    if (width <= 0) return {};
    auto fits = [&](const std::string& value) { return renderer.measureTextWidth(value,13,FontWeight::Semibold) <= width; };
    if (fits(label)) return label;
    if (!fits("…")) return {};
    std::vector<size_t> boundaries{0};
    for (size_t i = 1; i < label.size(); ++i) if ((static_cast<unsigned char>(label[i]) & 0xc0) != 0x80) boundaries.push_back(i);
    boundaries.push_back(label.size());
    auto trimmed = [&](size_t count) {
        const auto leading = (count + 1) / 2;
        const auto trailing = count / 2;
        return label.substr(0, boundaries[leading]) + "…" + label.substr(boundaries[boundaries.size() - trailing - 1]);
    };
    size_t low = 0, high = boundaries.size() - 1;
    while (low + 1 < high) {
        auto middle = (low + high) / 2;
        if (fits(trimmed(middle))) low = middle;
        else high = middle;
    }
    return trimmed(low);
}

} // namespace

std::string WebsiteDataRecord::detailSummary() const {
    std::string detail;
    if (cookieCount > 0) detail = std::to_string(cookieCount) + (cookieCount == 1 ? " cookie" : " cookies");
    else if (hasCookies) detail = "Cookies";
    if (hasCache) detail += detail.empty() ? "Cache" : ", Cache";
    return detail.empty() ? "Stored data" : detail;
}

struct WebsiteDataModel::State {
    Records all, displayed;
    std::string query, error;
    std::set<std::string> selection;
    std::optional<size_t> anchor;
    bool loading = false, removing = false;
    uint64_t revision = 0;
};

WebsiteDataModel::WebsiteDataModel() : state_(std::make_shared<State>()) {}
void WebsiteDataModel::resetRecords() { state_ = std::make_shared<State>(); }

const std::string& WebsiteDataModel::searchQuery() const { return state_->query; }
const WebsiteDataModel::Records& WebsiteDataModel::allRecords() const { return state_->all; }
const WebsiteDataModel::Records& WebsiteDataModel::displayedRecords() const { return state_->displayed; }
const std::string& WebsiteDataModel::error() const { return state_->error; }
bool WebsiteDataModel::isLoading() const { return state_->loading; }
bool WebsiteDataModel::isRemoving() const { return state_->removing; }
bool WebsiteDataModel::canRemoveSelected() const { return !isLoading() && !isRemoving() && !state_->selection.empty(); }
bool WebsiteDataModel::canRemoveAll() const { return !isLoading() && !isRemoving() && !state_->all.empty(); }

void WebsiteDataModel::filter(State& state) {
    const auto query = normalizedQuery(state.query);
    state.displayed.clear();
    std::set<std::string> visibleDomains;
    for (const auto& record : state.all) {
        if (!query.empty() && lower(record.domain).find(query) == std::string::npos) continue;
        state.displayed.push_back(record);
        visibleDomains.insert(record.domain);
    }
    // Selection follows actual domain identity, never a row index repurposed by filtering.
    std::erase_if(state.selection, [&](const auto& domain) { return !visibleDomains.contains(domain); });
    state.anchor.reset();
}

void WebsiteDataModel::reloadRecords() {
    auto& state = *state_;
    if (state.loading || state.removing) return;
    state.error.clear();
    if (!fetchRecords) { state.error = "Website data is unavailable."; return; }
    state.loading = true;
    const auto revision = ++state.revision;
    std::weak_ptr<State> weak = state_;
    fetchRecords([weak, revision](Records records) {
        auto state = weak.lock();
        if (!state || !state->loading || state->revision != revision) return;
        state->loading = false;
        std::stable_sort(records.begin(), records.end(), [](const auto& a, const auto& b) {
            return lower(a.domain) < lower(b.domain);
        });
        state->all = std::move(records);
        filter(*state);
    });
}
void WebsiteDataModel::setSearchQuery(std::string query) {
    state_->query = std::move(query);
    filter(*state_);
}
std::vector<std::string> WebsiteDataModel::selectedDomains() const {
    std::vector<std::string> result;
    for (const auto& record : state_->displayed) if (state_->selection.contains(record.domain) &&
        std::find(result.begin(), result.end(), record.domain) == result.end()) result.push_back(record.domain);
    return result;
}
bool WebsiteDataModel::selected(size_t row) const {
    return row < state_->displayed.size() && state_->selection.contains(state_->displayed[row].domain);
}
void WebsiteDataModel::clearSelection() {
    state_->selection.clear();
    state_->anchor.reset();
}
void WebsiteDataModel::selectAll() {
    if (isLoading() || isRemoving()) return;
    for (const auto& record : state_->displayed) state_->selection.insert(record.domain);
}
void WebsiteDataModel::setSelectedDomains(const std::vector<std::string>& domains) {
    if (isLoading() || isRemoving()) return;
    state_->selection.clear();
    state_->anchor.reset();
    for (const auto& record : state_->displayed)
        if (std::find(domains.begin(), domains.end(), record.domain) != domains.end())
            state_->selection.insert(record.domain);
}

void WebsiteDataModel::selectRow(size_t row, bool toggle, bool range) {
    if (row >= state_->displayed.size() || isLoading() || isRemoving()) return;
    const auto& domain = state_->displayed[row].domain;
    if (range && state_->anchor && *state_->anchor < state_->displayed.size()) {
        if (!toggle) state_->selection.clear();
        for (size_t i = std::min(row, *state_->anchor); i <= std::max(row, *state_->anchor); ++i)
            state_->selection.insert(state_->displayed[i].domain);
    } else {
        if (toggle) {
            if (!state_->selection.erase(domain)) state_->selection.insert(domain);
        } else {
            state_->selection = {domain};
        }
        state_->anchor = row;
    }
}

bool WebsiteDataModel::removeSelectedRecords() { return beginRemoval(false); }
bool WebsiteDataModel::removeAllRecords() { return beginRemoval(true); }
bool WebsiteDataModel::beginRemoval(bool all) {
    if (all ? !canRemoveAll() : !canRemoveSelected()) return false;
    auto domains = all ? std::vector<std::string>{} : selectedDomains();
    if ((all && !removeAll) || (!all && !removeDomains)) { state_->error = "Website data is unavailable."; return false; }
    state_->removing = true;
    state_->error.clear();
    const auto revision = ++state_->revision;
    std::weak_ptr<State> weak = state_;
    auto finished = [weak, revision, all, domains](bool success) {
        auto state = weak.lock();
        if (!state || !state->removing || state->revision != revision) return;
        state->removing = false;
        if (success) {
            if (all) state->all.clear();
            else std::erase_if(state->all, [&](const auto& record) { return std::find(domains.begin(), domains.end(), record.domain) != domains.end(); });
            state->selection.clear();
            filter(*state);
        } else state->error = "Website data could not be removed.";
    };
    if (all) removeAll(std::move(finished));
    else removeDomains(domains, std::move(finished));
    return true;
}

std::string WebsiteDataModel::emptyState() const {
    if (isLoading() || !state_->displayed.empty()) return "";
    return state_->all.empty() ? "No stored website data" : "No matching websites";
}

void WebsiteDataSheet::open() {
    if (sheet_.isOpen()) return;
    // An earlier fetch can finish after dismissal and a profile switch.
    // Its callbacks only hold a weak reference to the previous state.
    resetRecords();
    search_ = TextEditState{};
    searchFocused_ = true;
    table_ = TableView{};
    tableRecords_.clear();
    table_.config.showHeader = false;
    table_.config.rowHeight = kRowHeight;
    table_.config.allowsColumnResizing = false;
    table_.config.hoverColor = Vec4{};
    table_.config.backgroundColor = Vec4{};
    table_.overlay = true;
    table_.setColumns({{"website", "", 100, 1, 0, false, true}});
    table_.onSelectionChange = [this](const auto& domains) { setSelectedDomains(domains); };
    table_.onDelete = [this](const auto&) { removeSelectedRecords(); };
    time_ = 0;
    clearPressed_ = false;
    setSearchQuery("");
    clearSelection();
    configureGlassCapsuleButton(removeBtn_, "Remove");
    configureGlassCapsuleButton(removeAllBtn_, "Remove All");
    configureGlassCapsuleButton(doneBtn_, "Done", true);
    for (auto* btn : {&removeBtn_, &removeAllBtn_, &doneBtn_}) btn->blur();
    removeBtn_.config.onClick = [this] { removeSelectedRecords(); };
    removeAllBtn_.config.onClick = [this] { removeAllRecords(); };
    doneBtn_.config.onClick = [this] { dismiss(); };
    sheet_.size = {520,440};
    sheet_.dismissOnOutsideClick = false;
    sheet_.style.cornerRadius = 16;
    sheet_.open();
    reloadRecords();
}
void WebsiteDataSheet::dismiss() {
    search_.handleMouseUp();
    clearPressed_ = false;
    removeBtn_.blur();
    removeAllBtn_.blur();
    doneBtn_.blur();
    sheet_.dismiss();
}
void WebsiteDataSheet::tick(float dt) {
    if (!isOpen()) return;
    time_ += std::max(0.f, dt);
    for (auto* button : {&removeBtn_, &removeAllBtn_, &doneBtn_}) button->tick(dt);
}
void WebsiteDataSheet::syncSearch() {
    if (search_.text == searchQuery()) return;
    setSearchQuery(search_.text);
    table_.setScrollOffsetY(0);
    syncTable();
}
void WebsiteDataSheet::syncTable() {
    if (tableRecords_ != displayedRecords()) {
        auto selection = selectedDomains();
        tableRecords_ = displayedRecords();
        std::vector<TableRow> rows;
        rows.reserve(tableRecords_.size());
        for (const auto& record : tableRecords_) rows.push_back({record.domain, {record.domain}});
        table_.setRows(rows);
        table_.setSelectedRowIds(selection);
    }
    auto selection = selectedDomains();
    if (selection != table_.selectedRowIds()) table_.setSelectedRowIds(selection);
    table_.setEnabled(!isLoading() && !isRemoving());
}

bool WebsiteDataSheet::input(const InputEvent& e) {
    using E = InputEvent;
    if (!isOpen()) return false;
    continueSheetDrag(sheet_, e);
    syncTable();
    removeBtn_.setEnabled(canRemoveSelected());
    removeAllBtn_.setEnabled(canRemoveAll());
    doneBtn_.setEnabled(true);
    if (e.type == E::FocusLost || e.type == E::Cancel) {
        search_.handleMouseUp();
        clearPressed_ = false;
        removeBtn_.input(e);
        removeAllBtn_.input(e);
        doneBtn_.input(e);
        table_.input(e);
        return false;
    }
    if (e.type == E::KeyDown) {
        if (e.keyCode == KeyCode::Escape || e.keyCode == KeyCode::Return || e.keyCode == KeyCode::KeypadEnter) {
            dismiss();
            return true;
        }
        if (e.keyCode == KeyCode::Tab) {
            searchFocused_ = !searchFocused_;
            table_.setFocused(!searchFocused_);
            if (searchFocused_) search_.selectAll(time_);
            return true;
        }
        if (searchFocused_) {
            search_.handleKey(e,time_);
            syncSearch();
            return true;
        }
        table_.input(e);
        return true;
    }
    const Vec2 pointer{e.x,e.y};
    if (e.type == E::Scroll && contains(listRect_,pointer)) {
        auto scroll = e;
        if (!scroll.precise) scroll.dy *= kRowHeight;
        table_.input(scroll);
        return true;
    }
    if (removeBtn_.input(e) || removeAllBtn_.input(e) || doneBtn_.input(e)) return true;
    if (clearPressed_) {
        if (e.type == E::MouseUp) {
            clearPressed_ = false;
            if (clearRect_.w > 0 && contains(clearRect_.inset(-3), pointer)) {
                search_.setText(""); searchFocused_ = true; table_.setFocused(false); syncSearch();
            }
            return true;
        }
        if (e.type == E::MouseMove) return true;
    }
    if (e.type == E::MouseMove && search_.mouseSelecting) search_.handleMouseDrag(e.x,time_);
    if (e.type == E::MouseUp) search_.handleMouseUp();
    if (e.type != E::MouseDown) { table_.input(e); return true; }
    if (contains(clearRect_.inset(-3),pointer) && clearRect_.w > 0) {
        clearPressed_ = true;
        return true;
    }
    if (contains(searchRect_,pointer)) {
        searchFocused_ = true;
        table_.setFocused(false);
        search_.handleMouseDown(e.x,e.clickCount,e.shift,time_);
        return true;
    }
    searchFocused_ = false;
    if (contains(listRect_,pointer)) table_.input(e);
    else {
        table_.setFocused(false);
        if (!removeBtn_.frame.contains(pointer) && !removeAllBtn_.frame.contains(pointer))
            sheet_.input(e);
    }
    return true;
}

void WebsiteDataSheet::draw(const ElementContext& ctx, DrawList& out, Renderer& renderer, const ThemeColors& tc) {
    if (!sheet_.isRendered()) return;
    sheet_.margin = std::max(8.f,std::min(68.f,(ctx.vpH-440.f)*.5f));
    if (search_.text != searchQuery()) search_.setText(searchQuery());
    sheet_.content = [&](const ElementContext& c, DrawList& dl, Rect r, ControlState) {
        const float x = r.x+20, right = r.right()-20, width = std::max(0.f,right-x);
        const auto boundsClip = clip(r);
        auto rect = [&](Rect box,float radius,Vec4 color,Vec4 border = {},float stroke=0,Vec4 clipping = {}) {
            dl.uiOverlayRects.push_back(makeRectCmd(c,box,radius,color,border,stroke,{},0,0,clipping.z > 0 ? clipping : boundsClip));
        };
        auto text = [&](const std::string& value,float tx,float y,float size,FontWeight weight,Vec4 color,int align=0,Vec4 clipping = {}) {
            putTextCmd(c,dl,value,tx,y,size,weight,color,align,2,clipping.z > 0 ? clipping : boundsClip);
        };
        text("Manage Website Data",x,r.y+26,15,FontWeight::Bold,tc.textPrimary);
        const std::string subtitle = "These websites have stored data that can be used to track your browsing. Removing data may sign you out of websites.";
        float y = r.y+44;
        std::string line;
        for (size_t pos=0;pos<subtitle.size();) {
            auto end = subtitle.find(' ',pos);
            auto word = subtitle.substr(pos,end-pos);
            auto next = line.empty() ? word : line+" "+word;
            if (!line.empty() && renderer.measureTextWidth(next,12,FontWeight::Regular)>width) {
                text(line,x,y,12,FontWeight::Regular,tc.textSecondary);
                y+=16; line=std::move(word);
            } else line=std::move(next);
            if (end==std::string::npos) break;
            pos=end+1;
        }
        if (!line.empty()) { text(line,x,y,12,FontWeight::Regular,tc.textSecondary); y+=16; }
        searchRect_ = {x,y+4,width,26};
        TextFieldConfig field;
        field.useGlassSurface = true; field.padX=9; field.showFocusRing = false;
        field.fontSize=12.5f; field.fontWeight=FontWeight::Regular;
        ElementContext editing=c; editing.time=time_;
        editing.pointerDown &= search_.mouseSelecting || clearPressed_;
        clearRect_ = drawTextField(editing,dl,renderer,tc,searchRect_,search_,"Search",searchFocused_,boundsClip,-1,7,-1,-1,1,true,"sf:magnifyingglass",&field);
        const float buttonY = r.bottom() - 16.f - 24.f;
        removeBtn_.frame = {x, buttonY, 78.f, 24.f};
        removeAllBtn_.frame = {removeBtn_.frame.right() + 8.f, buttonY, 102.f, 24.f};
        doneBtn_.frame = {right - 76.f, buttonY, 76.f, 24.f};
        removeBtn_.setEnabled(canRemoveSelected());
        removeAllBtn_.setEnabled(canRemoveAll());
        doneBtn_.setEnabled(true);
        Rect card{x,searchRect_.bottom()+10,width,std::max(0.f,buttonY-14-searchRect_.bottom()-10)};
        drawSettingsGlassPanel(c, dl, card, 12.f);
        listRect_={card.x+2,card.y+2,std::max(0.f,card.w-4),std::max(0.f,card.h-4)};
        const auto listClip=clip(listRect_);
        syncTable();
        table_.frame = listRect_;
        if (isLoading()) {
            const auto center=listRect_.center();
            for (int i=0;i<12;++i) {
                const float angle=float(i)*.5235988f+time_*6;
                auto dot=tc.textSecondary; dot.w*=.15f+.07f*float(i);
                rect({center.x+std::cos(angle)*9-1.5f,center.y+std::sin(angle)*9-1.5f,3,3},1.5f,dot,{},0,listClip);
            }
        } else if (displayedRecords().empty()) {
            text(emptyState(),listRect_.center().x,listRect_.center().y,13,FontWeight::Medium,tc.textSecondary,1,listClip);
        } else {
            table_.config.selectionColor = tc.accentBlue;
            table_.customCellRenderer = [this, tc](const TableCellDrawContext& cell, const ElementContext& context,
                                                 DrawList& list, Renderer& r) {
                if (cell.visibleRowIndex >= tableRecords_.size()) return;
                const auto& record = tableRecords_[cell.visibleRowIndex];
                const auto detail = record.detailSummary();
                const float detailWidth = r.measureTextWidth(detail, 12, FontWeight::Regular);
                const auto domain = middleEllipsis(r, record.domain, std::max(0.f, cell.rowRect.w - 34 - detailWidth));
                const auto bounds = clip(cell.rowRect);
                putTextCmd(context, list, domain, cell.rowRect.x + 12, cell.rowRect.center().y,
                           13, FontWeight::Semibold, cell.selected ? Vec4::hex(0xffffff) : tc.textPrimary, 0, 2, bounds);
                putTextCmd(context, list, detail, cell.rowRect.right() - 12, cell.rowRect.center().y,
                           12, FontWeight::Regular, cell.selected ? Vec4::hex(0xffffff,.83f) : tc.textSecondary, 2, 2, bounds);
            };
            table_.draw(c, dl, renderer, listRect_);
        }
        removeBtn_.draw(c, dl, boundsClip);
        removeAllBtn_.draw(c, dl, boundsClip);
        doneBtn_.draw(c, dl, boundsClip);
    };
    sheet_.draw(ctx,out);
}

} // namespace safarium
