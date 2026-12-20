#pragma once

#include "browsing_stores.hpp"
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
    store.addTask(url, "Legacy");
    check(store.tasks().size() == 1 && !store.nextDue(anchor + 86400),
          "Legacy drafts remain visible without scheduling unconfigured checks");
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
          saved->nextCheck == anchor + 300 && store.tasksForURL(url).size() == 1,
          "Create repeating notification with anchored cadence");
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
