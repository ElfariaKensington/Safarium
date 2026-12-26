#pragma once

#include "website_data.hpp"
#include <stdexcept>

inline void runWebsiteDataTests() {
    using namespace safarium;
    auto check = [](bool good,const char* message) { if (!good) throw std::runtime_error(message); };
    const WebsiteDataModel::Records initial = {
        {"gamma.net",0,false,true}, {"beta.org",2,true,true}, {"Alpha.com",14,true,false}
    };
    check(initial[0].detailSummary()=="Cache" && initial[1].detailSummary()=="2 cookies, Cache" &&
          initial[2].detailSummary()=="14 cookies" && WebsiteDataRecord{"a.example",1,true,true}.detailSummary()=="1 cookie, Cache" &&
          WebsiteDataRecord{"b.example",0,true,false}.detailSummary()=="Cookies" &&
          WebsiteDataRecord{"c.example",0,false,false}.detailSummary()=="Stored data", "Website data detail summaries");
    WebsiteDataModel model;
    WebsiteDataModel::FetchCompletion fetch;
    WebsiteDataModel::RemoveCompletion finish;
    int fetchCount=0,removeAllCount=0;
    std::vector<std::string> removed;
    model.fetchRecords=[&](auto callback) { ++fetchCount; fetch=std::move(callback); };
    model.removeDomains=[&](const auto& domains,auto callback) { removed=domains; finish=std::move(callback); };
    model.removeAll=[&](auto callback) { ++removeAllCount; finish=std::move(callback); };
    model.reloadRecords(); model.reloadRecords();
    check(fetchCount==1 && model.isLoading() && !model.canRemoveSelected() && !model.canRemoveAll() && model.emptyState().empty(),
          "Website data loads once and disables actions while fetching");
    fetch(initial);
    check(!model.isLoading() && model.displayedRecords().size()==3 && model.displayedRecords()[0].domain=="Alpha.com" &&
          model.displayedRecords()[1].domain=="beta.org" && !model.canRemoveSelected() && model.canRemoveAll() &&
          model.emptyState().empty(), "Website data results sort case-insensitively and initialize controls");
    model.setSearchQuery("  BeTA  ");
    check(model.displayedRecords().size()==1 && model.displayedRecords()[0].domain=="beta.org", "Search trims and matches domains case-insensitively");
    model.selectRow(0);
    model.setSearchQuery("gamma");
    check(model.selectedDomains().empty() && !model.canRemoveSelected(), "Filtering removes hidden selection rather than reusing stale row index");
    model.setSearchQuery("");
    model.selectRow(0); model.selectRow(2,false,true);
    check(model.selectedDomains().size()==3, "Shift-range selection includes adjacent visible rows");
    model.selectRow(1,true,false);
    check(model.selectedDomains()==std::vector<std::string>{"Alpha.com","gamma.net"} && model.canRemoveSelected(),
          "Modifier selection can remove one item from a range");
    check(model.removeSelectedRecords() && model.isRemoving() && removed==std::vector<std::string>{"Alpha.com","gamma.net"} &&
          !model.canRemoveSelected() && !model.canRemoveAll() && !model.removeSelectedRecords(), "Selective removal sends only selected domains and suppresses duplicate operations");
    finish(false);
    check(!model.isRemoving() && model.allRecords().size()==3 && model.canRemoveSelected() && !model.error().empty(),
          "Failed removal keeps records and selection available for retry");
    check(model.removeSelectedRecords(), "Selective removal retries");
    finish(true);
    check(model.displayedRecords().size()==1 && model.displayedRecords()[0].domain=="beta.org" && model.selectedDomains().empty() &&
          !model.canRemoveSelected() && model.canRemoveAll() && model.error().empty(), "Successful selective removal updates model and clears selection");
    model.setSearchQuery("absent");
    check(model.displayedRecords().empty() && model.emptyState()=="No matching websites" && model.canRemoveAll(),
          "Remove All remains available for unfiltered records even if there are no search matches");
    check(model.removeAllRecords() && removeAllCount==1 && model.isRemoving(), "Remove All calls the full backend removal once");
    finish(true);
    check(model.allRecords().empty() && model.displayedRecords().empty() && !model.canRemoveSelected() && !model.canRemoveAll() &&
          model.emptyState()=="No stored website data", "Remove All clears records and sets the empty state");
    model.reloadRecords();
    fetch({});
    check(model.emptyState()=="No stored website data" && fetchCount==2, "Reload after removal preserves the empty state");
    WebsiteDataModel::FetchCompletion late;
    {
        WebsiteDataModel temporary;
        temporary.fetchRecords=[&](auto completion) { late=std::move(completion); };
        temporary.reloadRecords();
    }
    late(initial); // Completion after destruction must be harmless.
    WebsiteDataSheet sheet;
    sheet.fetchRecords=[&](auto completion) { completion(initial); };
    sheet.open();
    check(sheet.isOpen() && sheet.allRecords().size()==3, "Opening the sheet automatically loads records");
    auto escape=lg::InputEvent::signal(lg::InputEvent::KeyDown); escape.keyCode=lg::KeyCode::Escape;
    check(sheet.input(escape) && !sheet.isOpen(), "Escape dismisses the website data sheet");
    sheet.fetchRecords=[&](auto completion) { late=std::move(completion); };
    sheet.open();
    sheet.input(escape);
    sheet.fetchRecords=[](auto completion) { completion({{"work.example", 1, true, false}}); };
    sheet.open();
    late(initial);
    check(!sheet.isLoading() && sheet.allRecords().size()==1 && sheet.allRecords().front().domain=="work.example",
          "Reopened website data ignores a late result from the previous profile");
    sheet.dismiss();
}
