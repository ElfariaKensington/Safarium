#pragma once

#include "browsing_stores.hpp"
#include "json_lite.hpp"
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

inline void runNotifyStoreTests() {
    using namespace safarium;
    namespace fs = std::filesystem;
    auto check = [](bool condition, const char* message) {
        if (!condition) throw std::runtime_error(message);
    };
    const auto path = fs::path(BrowserSettingsStore::appSupportDir()) / "NotifyMe.json";
    check(!fs::exists(path), "Notify store tests require an empty isolated profile");

    const double anchor = 1700000000.125;
    const std::string url = "https://notify.example/status";
    NotifyMeStore store;
    check(sameNotifyPage(url + "/?b=1&a=2&utm_campaign=test", url + "?a=2&b=1") &&
          sameNotifyPage(url + "?a=1&b=2&", url + "?a=1&b=2") &&
          !sameNotifyPage(url + "?a=1&&b=2", url + "?a=1&b=2") &&
          !sameNotifyPage(url + "#one", url + "#two") &&
          !sameNotifyPage(url + "?q=x&q=y", url + "?q=y&q=x") &&
          !sameNotifyPage(url + "?client=a", url + "?client=b") &&
          !sameNotifyPage(url, "http://notify.example/status") &&
          !sameNotifyPage(url, "https://notify.example:8080/status"),
          "Ignore marketing and parameter ordering without conflating distinct alert pages");
    store.addTask(url, "Legacy");
    store.addTask(url + "?utm_source=repeat", "Second draft");
    check(store.tasks().size() == 1 && !store.nextDue(anchor + 86400),
          "One draft per page remains visible without scheduling unconfigured checks");
    const auto legacyID = store.tasks().front().id;
    NotifyMeStore legacyReload;
    check(legacyReload.tasks().size() == 1 && legacyReload.tasks().front().id == legacyID &&
          !legacyReload.tasks().front().isValid(), "Legacy draft round trips");
    check(store.removeTask(legacyID), "Remove legacy draft");

    const NotifyTarget target{"#status", "div", "Current status"};
    const NotifyCondition condition{NotifyOperation::contains, std::string("Ready"), std::nullopt};
    const NotifySample before{"Waiting", "en-US"}, ready{"Ready to ship", "en-US"}, readyAgain{"READY NOW", "en-US"};
    NotifyMeTask repeating;
    repeating.url = url;
    repeating.prompt = "Notify when ready";
    repeating.summary = "Ready to ship";
    repeating.target = target;
    repeating.condition = condition;
    repeating.schedule = {5, NotifyFrequency::minutes, 0, 0, {}};
    repeating.previousDigest = before.digest();
    auto saved = store.saveTask(repeating, anchor);
    check(saved && saved->isValid() && saved->scheduleStart == anchor &&
          saved->nextCheck == anchor + 300 && store.taskForURL(url),
          "Create repeating notification with anchored cadence");
    auto conflict = repeating;
    conflict.url += "/?utm_source=other";
    conflict.prompt = "Conflicting setup in another window";
    const auto savedRevision = store.revision();
    check(!store.saveTask(conflict, anchor + 1) && store.revision() == savedRevision &&
          store.tasks().size() == 1 && store.tasks()[0].id == saved->id && store.tasks()[0].prompt == repeating.prompt,
          "A concurrent setup cannot replace a reminder for an equivalent page");
    conflict.id = saved->id;
    conflict.url = url + "?item=2";
    check(!store.saveTask(conflict, anchor + 1), "Editing cannot move an alert onto a different page");
    NotifyMeStore reopened;
    check(reopened.tasks().size() == 1 && reopened.tasks()[0].scheduleStart == anchor &&
          reopened.tasks()[0].nextCheck == anchor + 300 && reopened.tasks()[0].condition == condition,
          "Schedule and digest persist at fractional timestamp precision");

    check(!store.beginDueCheck(anchor + 299), "Not due before first check");
    auto run = store.beginDueCheck(anchor + 300);
    check(run && store.isCurrent(*run) && !store.beginDueCheck(anchor + 300), "Only one in-flight check");
    auto matching = store.evaluate(*run, ready);
    check(matching && matching->notify && matching->matching &&
          store.noticeFor(*run, matching) == std::optional<std::string>("Ready to ship"),
          "Fresh condition generates a notice");
    check(store.finishCheck(*run, matching, false, anchor + 340), "Refused delivery advances schedule");
    check(store.tasks()[0].nextCheck == anchor + 600 && !store.tasks()[0].wasMatching &&
          store.tasks()[0].previousDigest == before.digest(),
          "Refused repeating delivery preserves last successful baseline");
    run = store.beginDueCheck(anchor + 600);
    matching = store.evaluate(*run, ready);
    check(run && matching && matching->notify && store.finishCheck(*run, matching, true, anchor + 605),
          "Retry alerts on later repeating check");
    check(store.tasks()[0].wasMatching && store.tasks()[0].previousDigest == ready.digest(),
          "Successful delivery updates condition and digest");

    run = store.beginDueCheck(anchor + 900);
    matching = store.evaluate(*run, readyAgain);
    check(run && matching && !matching->notify && matching->matching && !store.noticeFor(*run, matching) &&
          store.finishCheck(*run, matching, false, anchor + 901), "Ongoing match does not alert");
    check(store.tasks()[0].previousDigest == readyAgain.digest(), "Silent successful sample updates digest");
    run = store.beginDueCheck(anchor + 1200);
    auto unmatched = store.evaluate(*run, before);
    check(run && unmatched && !unmatched->matching && store.finishCheck(*run, unmatched, false, anchor + 1201),
          "Condition must return false before alerting again");
    run = store.beginDueCheck(anchor + 1500);
    auto fresh = store.evaluate(*run, ready);
    check(run && fresh && fresh->notify, "Returning condition alerts again");

    auto edit = store.tasks()[0];
    auto edited = store.saveTask(edit, anchor + 1501);
    check(edited && edited->scheduleStart == anchor && edited->nextCheck == anchor + 1500 &&
          !store.isCurrent(*run) && !store.finishCheck(*run, fresh, true, anchor + 1502),
          "Editing preserves cadence and invalidates stale in-flight results");
    edit = *edited;
    edit.schedule.interval = 10;
    edited = store.saveTask(edit, anchor + 1502);
    check(edited && edited->scheduleStart == anchor + 1502 && edited->nextCheck == anchor + 2102 &&
          edited->previousDigest == before.digest(), "Changing cadence starts a new anchor, keeps baseline");
    check(store.removeTask(edited->id), "Remove repeating notification");

    NotifyMeTask clock = repeating;
    clock.url = "https://www.google.com/search?q=time&client=safari&sca_esv=abc&channel=test&sxsrf=first&source=hp&ei=x&iflsig=y&uact=5&oq=time&gs_lp=z&sclient=test";
    clock.condition = NotifyCondition{NotifyOperation::contains, "10:17:", {}};
    clock.schedule.interval = 1;
    const double minute = std::floor(anchor / 60) * 60 + 60;
    auto alert = store.saveTask(clock, minute - 7);
    check(alert && alert->nextCheck == minute && !store.nextDue(minute - 1),
          "Clock created at :53 starts checking at the next minute");
    const std::string search = "https://www.google.com/search?";
    check(NotifyMeStore().taskForURL(search + "client=safari&sca_esv=def&channel=test&sxsrf=second&q=time&source=hp&fbs=x&ved=z&ictx=1&biw=1200&bih=800&dpr=2") &&
          store.taskForURL(search + "q=time") &&
          store.taskForURL(search + "q=time&sei=another-visit") &&
          !store.taskForURL(search + "q=time&start=10") &&
          !store.taskForURL(search + "q=timer") &&
          !store.taskForURL(search + "q=time&tbm=isch") &&
          !store.taskForURL("https://example.com/search?q=time"),
          "Search alerts survive tracking changes without crossing queries, modes or hosts");
    run = store.beginDueCheck(minute);
    matching = store.evaluate(*run, {"10:17:04", "en"});
    check(matching && matching->notify && store.finishCheck(*run, matching, true, minute + 4) &&
          store.tasks().front().nextCheck == minute + 60 && store.removeTask(alert->id),
          "A matching clock stays on minute boundaries after delivery");

    auto misparsed = clock;
    misparsed.prompt = "when the time in page hits 12:13 or above";
    misparsed.condition = NotifyCondition{NotifyOperation::atLeast, {}, 13};
    misparsed.wasMatching = true;
    auto old = store.saveTask(misparsed, minute - 7);
    check(old && store.load(), "Reload numeric rule from earlier clock setup");
    run = store.beginDueCheck(minute);
    check(run && run->task.id == old->id && run->task.target == NotifyPlan::pageTarget &&
          run->task.condition->isClockThreshold() && !run->task.wasMatching,
          "Rebind old numeric selector and discard unrelated baseline");
    matching = store.evaluate(*run, {"12:14:01", "en"});
    check(matching && matching->notify && store.finishCheck(*run, matching, true, minute + 2) &&
          store.load() && store.tasks().front().wasMatching && store.removeTask(old->id),
          "Repaired clock threshold survives reload without sending a duplicate");

    NotifyMeTask once = repeating;
    once.summary = "One-time check";
    once.schedule.onceAt = anchor + 120;
    check(!store.saveTask(once, anchor + 100), "One-off configuration requires future time");
    auto oneOff = store.saveTask(once, anchor);
    check(oneOff && oneOff->nextCheck == anchor + 120, "One-off creation");
    run = store.beginDueCheck(anchor + 120);
    unmatched = store.evaluate(*run, before);
    auto notice = store.noticeFor(*run, unmatched, anchor + 121);
    check(run && unmatched && !unmatched->notify && notice && notice->find("not met: One-time check") != std::string::npos,
          "One-off check reports even when rule does not hold");
    check(store.finishCheck(*run, unmatched, false, anchor + 121), "Refused one-off outcome persists");
    NotifyMeStore pendingReload;
    check(pendingReload.tasks().size() == 1 && pendingReload.tasks()[0].pendingNotice == notice &&
          pendingReload.tasks()[0].nextCheck == anchor + 181, "Pending notice survives reopen with one-minute retry");
    run = store.beginDueCheck(anchor + 181);
    check(run && !store.evaluate(*run, ready) && store.noticeFor(*run, {}) == notice &&
          store.finishCheck(*run, {}, true, anchor + 182) && store.tasks().empty(),
          "Retry delivers original notice without rechecking page, then removes one-off");

    oneOff = store.saveTask(once, anchor);
    run = store.beginDueCheck(anchor + 120);
    check(run && store.finishCheck(*run, {}, false, anchor + 122) &&
          store.tasks()[0].nextCheck == anchor + 422 && !store.tasks()[0].pendingNotice,
          "Unreadable one-off page retries in five minutes");
    run = store.beginDueCheck(anchor + 120 + 21601);
    check(run && store.finishCheck(*run, {}, false, anchor + 120 + 21601) && store.tasks().empty(),
          "Unfulfilled one-off expires six hours after scheduled check");

    NotifyMeTask ai = repeating;
    ai.prompt = "Review evidence";
    ai.summary = "Changed evidence";
    ai.target.reset();
    ai.condition.reset();
    ai.aiDestination = NotifyAIDestination{"openAI", ""};
    ai.priorEvidence = std::vector<std::string>{"initial"};
    auto aiTask = store.saveTask(ai, anchor);
    check(aiTask && aiTask->isValid(), "Authorized AI destination metadata is stored");
    run = store.beginDueCheck(anchor + 300);
    check(run && !store.evaluate(*run, ready), "Local evaluation does not execute AI");
    NotifyCheckResult external{true, true, {}, std::vector<std::string>{"revised"}};
    check(store.finishCheck(*run, external, true, anchor + 301) &&
          store.tasks()[0].priorEvidence == external.evidence, "Successful external result updates evidence");
    check(store.removeTask(aiTask->id), "Remove AI metadata task");

    auto otherPage = repeating;
    otherPage.url += "?item=2";
    auto later = store.saveTask(repeating, anchor + 30);
    auto first = store.saveTask(otherPage, anchor);
    run = store.beginDueCheck(anchor + 331);
    check(later && first && run && store.isCurrent(*run) && store.removeTask(first->id) &&
          !store.isCurrent(*run) && !store.finishCheck(*run, fresh, true, anchor + 332),
          "Deleting the earliest overdue alert rejects its in-flight completion");
    run = store.beginDueCheck(anchor + 333);
    check(run && store.finishCheck(*run, fresh, true, anchor + 333) &&
          NotifyMeStore().taskForURL(url) && store.tasks().front().wasMatching &&
          store.removeTask(later->id), "Next overdue task proceeds without reviving the deleted one");

    // Previous versions could persist several alerts for a single page.
    saved = store.saveTask(repeating, anchor);
    Json data;
    check(saved && Json::loadFile(path.string(), data) && data.aval.size() == 1, "Create legacy fixture");
    Json duplicate = data.aval.front();
    duplicate["id"] = "additional";
    duplicate["url"] = url + "?utm_source=legacy";
    duplicate["prompt"] = "Old second alert";
    data.push(std::move(duplicate));
    Json draft = Json::object();
    draft["url"] = url;
    draft["id"] = "draft";
    draft["prompt"] = "Unconfigured draft";
    data.aval.insert(data.aval.begin(), std::move(draft));
    check(Json::saveFile(path.string(), data) && store.load() && store.tasks().size() == 1 &&
          store.tasks().front().id == saved->id && store.taskForURL(url),
          "Load the first configured reminder over drafts and extra reminders");
    auto separate = store.saveTask(otherPage, anchor + 60);
    check(separate && Json::loadFile(path.string(), data) && data.aval.size() == 4 &&
          store.load() && store.tasks().size() == 2, "Unrelated saves preserve dormant legacy rows");
    run = store.beginDueCheck(anchor + 300);
    check(run && run->task.id == saved->id && store.finishCheck(*run, {}, false, anchor + 301) &&
          !store.beginDueCheck(anchor + 302), "Only the displayed reminder may run for this page");
    check(store.removeTask(saved->id) && store.load() && store.tasks().size() == 1 &&
          store.tasks().front().id == separate->id && !store.taskForURL(url) &&
          store.removeTask(separate->id), "Delete retires legacy copies and keeps other pages intact");
    saved = store.saveTask(repeating, anchor);
    check(saved && store.load() && Json::loadFile(path.string(), data) && data.aval.size() == 1 &&
          store.removeTask(saved->id), "Starting over does not recover old copies");

    // A corrupt profile is not overwritten by an attempted edit.
    std::ofstream(path, std::ios::trunc) << "[corrupt";
    NotifyMeStore corrupt;
    check(!corrupt.saveTask(repeating, anchor), "Malformed store fails closed");
    std::ifstream input(path);
    std::string contents((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    check(contents == "[corrupt", "Malformed store remains available for recovery");
    input.close();
    fs::remove(path);
}
