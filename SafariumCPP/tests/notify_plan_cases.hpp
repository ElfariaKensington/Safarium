#pragma once
#include "notify_plan.hpp"
#include <ctime>
#include <stdexcept>

inline void runNotifyPlanTests() {
    using namespace safarium;
    using Op = NotifyOperation;
    using Unit = NotifyFrequency;
    auto check = [](bool good, const char* message) { if (!good) throw std::runtime_error(message); };
    const std::vector<NotifyCandidate> shop = {
        {{"#title", "p", ""}, "Wireless Headphones", ""},
        {{"#rating", "p", ""}, "4.5 out of 5 stars", ""},
        {{"#price", "p", "Price"}, "$1,299.99", "Price"},
        {{"#availability", "p", ""}, "Currently unavailable.", ""},
        {{"#status", "p", ""}, "Order status: Processing", ""}
    };
    auto plan = [&](const std::string& prompt) { return NotifyPlan::make(prompt, shop); };
    auto appear = plan("Notify me when \"Tickets on sale\" appears");
    auto gone = plan("tell me when ‘Sold out’ disappears");
    auto inside = plan("when the page shows \"not available\"");
    auto contraction = plan("when the page doesn't show 'Tickets on sale'");
    check(appear && appear->condition == NotifyCondition{Op::contains, std::string("Tickets on sale"), {}} &&
          !appear->elementIndex && appear->isExact && gone && gone->condition == NotifyCondition{Op::doesNotContain, std::string("Sold out"), {}} &&
          inside && inside->condition.operation == Op::contains && inside->condition.text == "not available" &&
          contraction && contraction->condition.operation == Op::doesNotContain && contraction->condition.text == "Tickets on sale",
          "Exact quoted text, negative text and contraction planning");
    auto price = plan("Notify me when the price drops below $999.50");
    auto grouped = plan("price is 1.000 or less"), comma = plan("when the price falls to 899,90 €");
    check(price && price->condition == NotifyCondition{Op::below, {}, 999.5} && price->elementIndex == 2 && price->isExact &&
          price->summary == "Notify when the price goes below 999.5." &&
          grouped && grouped->condition == NotifyCondition{Op::atMost, {}, 1000} && comma &&
          comma->condition == NotifyCondition{Op::atMost, {}, 899.9} && !plan("when the temperature goes above 30"),
          "Numeric thresholds pick appropriate element and reject unrelated target");
    auto stock = plan("let me know when it's back in stock"), page = plan("Notify me when this page changes"),
         status = plan("when the order status changes"), drop = plan("tell me if the price drops");
    check(stock && stock->condition == NotifyCondition{Op::doesNotContain, std::string("currently unavailable"), {}} && stock->isExact &&
          page && !page->elementIndex && page->condition.operation == Op::changes && page->isExact && status && status->elementIndex == 4 &&
          status->isExact && drop && drop->elementIndex == 2 && drop->condition.operation == Op::changes && !drop->isExact,
          "Stock, page changes, element changes, and loose movement planning");
    auto mention = plan("when the page mentions Seattle");
    check(!plan("when a weekend show has accessible seating") && mention && !mention->isExact &&
          mention->condition == NotifyCondition{Op::contains, std::string("Seattle"), {}}, "Unclear descriptions fail while loose text is flagged");
    // Deterministic value-target rules ("time hits 00:30", numeric hits, status transitions) run locally without AI.
    const std::vector<NotifyCandidate> clockPage = {
        {{"#heading", "h2", ""}, "Current Time", ""},
        {{"#clock", "time", "Current time"}, "00:29:45", "Current time"},
        {{"#score", "span", "Score"}, "42", "Score"}
    };
    auto timeHit = NotifyPlan::make("current time hits 00:30", clockPage);
    auto timePageHit = NotifyPlan::make("time hits 00:30", shop);
    auto scoreHit = NotifyPlan::make("score reaches 100", clockPage);
    auto priceHit = plan("price hits $950");
    auto statusShipped = plan("order status changes to Shipped");
    check(timeHit && timeHit->isExact && timeHit->elementIndex == 1 &&
          timeHit->condition == NotifyCondition{Op::contains, std::string("00:30"), {}} &&
          timeHit->condition.matches(NotifySample{"0:30:12", "en"}, "") == true &&
          NotifyCondition{Op::contains, std::string("1:01"), {}}.matches(NotifySample{"01:01:36", "en"}, "") == true &&
          timePageHit && timePageHit->isExact && !timePageHit->elementIndex &&
          timePageHit->condition == NotifyCondition{Op::contains, std::string("00:30"), {}} &&
          scoreHit && scoreHit->isExact && scoreHit->elementIndex == 2 &&
          scoreHit->condition == NotifyCondition{Op::atLeast, {}, 100} &&
          priceHit && priceHit->isExact && priceHit->elementIndex == 2 &&
          priceHit->condition == NotifyCondition{Op::atMost, {}, 950} &&
          statusShipped && statusShipped->isExact && statusShipped->elementIndex == 4 &&
          statusShipped->condition == NotifyCondition{Op::contains, std::string("Shipped"), {}} &&
          !plan("Notify me when the listing looks appealing") && !plan("when temperature hits 30"),
          "Time, numeric target, and status transitions plan deterministically without AI");
    check(NotifyPlan::parseNumber("1,299.99") == 1299.99 && NotifyPlan::parseNumber("1.299,99") == 1299.99 &&
          NotifyPlan::parseNumber("12,5") == 12.5 && NotifyPlan::parseNumber("1,000") == 1000 &&
          NotifyPlan::parseNumber("1.000.000") == 1000000 && NotifyPlan::parseNumber("0.125") == 0.125 &&
          NotifyPlan::parseNumber("1\xc2\xa0" "299,99") == 1299.99 && !NotifyPlan::parseNumber("bad"), "Locale-neutral threshold parsing");
    NotifyCondition threshold{Op::below, {}, 1300};
    check(threshold.matches({"1.249,50 €", "de-DE"}, "") == true &&
          !threshold.matches({"1.249,50 € (was 1.399,00 €)", "de-DE"}, "") &&
          !threshold.matches({"Checking availability…", "en"}, "") &&
          NotifySample{"1\xe2\x80\xaf" "249,50 €", "fr-FR"}.numericValue() == 1249.5 &&
          NotifySample{"−123.5", "en"}.numericValue() == -123.5, "Localized samples require exactly one number");
    NotifyCondition equals{Op::equals, std::string("Available"), {}};
    auto first = evaluateNotify(equals, {"AVAILABLE", "en"}, "", false, false);
    auto repeated = evaluateNotify(equals, {"Available", "en"}, "", true, false);
    auto reset = evaluateNotify(equals, {"Unavailable", "en"}, "", true, false);
    check(first && first->notify && first->matching && repeated && !repeated->notify && repeated->matching &&
          reset && !reset->notify && !reset->matching && evaluateNotify(equals, {"Available", "en"}, "", reset->matching, false)->notify &&
          evaluateNotify(equals, {"Available", "en"}, "", true, true)->notify, "Fresh repeating match and one-off held condition");
    NotifySample friday{"Friday", "en"}, saturday{"Saturday", "en"};
    NotifyCondition changed{Op::changes, {}, {}};
    check(!evaluateNotify(changed, friday, friday.digest(), false, false)->notify &&
          evaluateNotify(changed, saturday, friday.digest(), true, false)->notify &&
          !evaluateNotify(changed, saturday, saturday.digest(), true, false)->notify &&
          NotifySample::digest("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "Change evaluation uses SHA-256 digest");
    check(changed.isValid() && !NotifyCondition{Op::contains, std::string(" "), {}}.isValid() &&
          !NotifyCondition{Op::above, {}, {}}.isValid() && isNotifyPageURL("https://example.com/tickets") &&
          !isNotifyPageURL("file:///tmp/test") && !isNotifyPageURL("https:///tickets") && !isNotifyPageURL("https://user@example.com/"),
          "Local condition and page URL validation");
    auto date = [](int year, int month, int day, int hour = 0, int minute = 0) {
        std::tm tm{};
        tm.tm_year = year - 1900; tm.tm_mon = month - 1; tm.tm_mday = day;
        tm.tm_hour = hour; tm.tm_min = minute; tm.tm_isdst = -1;
        return double(std::mktime(&tm));
    };
    auto start = date(2026, 12, 3, 10);
    NotifySchedule recurring{2, Unit::minutes, 0, 0, {}}, daily{1, Unit::days, 9, 30, {}}, monthly{1, Unit::months, 12, 0, {}};
    auto january = date(2026, 1, 31), february = date(2026, 2, 28, 12);
    check(recurring.isValid() && recurring.nextCheck(start + 9 * 60, start) == start + 10 * 60 &&
          recurring.summary(start) == "Check every 2 minutes" && daily.nextCheck(date(2026, 3, 7, 10), date(2026, 3, 7, 10)) == date(2026, 3, 8, 9, 30) &&
          daily.nextCheck(date(2026, 3, 7, 8), date(2026, 3, 7, 8)) == date(2026, 3, 7, 9, 30) &&
          monthly.nextCheck(january, january) == february && monthly.nextCheck(february, january) == date(2026, 3, 31, 12),
          "Anchored cadence, local daily clock time, and monthly short-month clamping");
    NotifySchedule once{1, Unit::days, 19, 1, date(2026, 12, 4, 19, 1)};
    check(once.isOneOff() && once.nextCheck(start, start) == *once.onceAt &&
          once.summary(date(2026, 12, 3, 8)).starts_with("Check once tomorrow at approximately") &&
          once.summary(date(2026, 12, 4, 8)).starts_with("Check once today at approximately") &&
          once.summary(date(2026, 11, 20)).starts_with("Check once on ") && !NotifySchedule{0, Unit::days, 0, 0, {}}.isValid(),
          "One-off scheduling, calendar labels, and validation");
}
