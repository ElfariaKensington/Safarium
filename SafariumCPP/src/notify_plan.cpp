#include "notify_plan.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cctype>
#include <clocale>
#include <cmath>
#include "utf8.hpp"
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <locale>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <type_traits>

namespace safarium {
namespace {
using Op = NotifyOperation;
using CandidateList = std::vector<NotifyCandidate>;

void replaceAll(std::string& value, const std::string& needle, const std::string& replacement) {
    if (needle.empty()) return;
    for (size_t pos = 0; (pos = value.find(needle, pos)) != std::string::npos; pos += replacement.size())
        value.replace(pos, needle.size(), replacement);
}
std::string normalizeSpaces(std::string text) {
    for (const auto* space : {"\xc2\xa0", "\xe2\x80\xaf", "\xe2\x80\x89", "\xe2\x80\x82", "\xe2\x80\x83"}) replaceAll(text, space, " ");
    return text;
}
std::string lower(const std::string& text) { return foldedBrowserText(text); }
std::string trim(std::string text) {
    text = normalizeSpaces(std::move(text));
    auto first = text.find_first_not_of(" \t\r\n\v\f");
    return first == std::string::npos ? "" : text.substr(first, text.find_last_not_of(" \t\r\n\v\f") - first + 1);
}
std::string compactWords(const std::string& raw) {
    std::istringstream input(normalizeSpaces(raw));
    std::string result;
    for (std::string word; input >> word;) { if (!result.empty()) result += ' '; result += word; }
    return result;
}
size_t charCount(const std::string& value) {
    return size_t(std::count_if(value.begin(), value.end(), [](unsigned char c) { return (c & 0xc0) != 0x80; }));
}
std::string shortened(const std::string& raw) {
    auto text = compactWords(raw);
    if (charCount(text) <= 60) return text;
    size_t count = 0, end = 0;
    for (; end < text.size(); ++end) if ((static_cast<unsigned char>(text[end]) & 0xc0) != 0x80 && ++count > 59) break;
    return text.substr(0, end) + "…";
}
std::optional<double> readDouble(const std::string& raw) {
    std::istringstream input(raw);
    input.imbue(std::locale::classic());
    double value;
    if (!(input >> value) || !input.eof() || !std::isfinite(value)) return std::nullopt;
    return value;
}
std::string formatNumber(double value) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(4) << value;
    auto text = out.str();
    while (text.back() == '0') text.pop_back();
    if (text.back() == '.') text.pop_back();
    return text;
}
std::optional<std::vector<std::string>> firstMatch(const std::string& pattern, const std::string& text) {
    std::smatch match;
    if (!std::regex_search(text, match, std::regex(pattern, std::regex::icase))) return std::nullopt;
    std::vector<std::string> groups;
    for (auto& part : match) groups.push_back(part.str());
    return groups;
}
bool matches(const std::string& pattern, const std::string& text) { return firstMatch(pattern, text).has_value(); }

std::string regexEscape(const std::string& text) {
    std::string result;
    for (char c : text) {
        if (std::string("\\.^$|()[]{}*+?").find(c) != std::string::npos) result += '\\';
        result += c;
    }
    return result;
}

std::string normalizeQuotes(std::string text) {
    for (const auto* q : {"“", "”", "„", "«", "»"}) replaceAll(text, q, "\"");
    for (const auto* q : {"‘", "’"}) replaceAll(text, q, "'");
    return text;
}
const std::string negativePattern = R"(\b(?:disappears?|goes away|is gone|gets removed|is removed|no longer|stops? (?:showing|saying|appearing|being)|(?:doesn'?t|does not|isn'?t|is not|not) (?:say|says|show|shows|contain|contains|mention|mentions|list|lists|appear|include|includes|display|displays))\b)";

std::optional<NotifyPlan> textPlan(const std::string& phrase, bool negative, bool exact) {
    NotifyCondition condition{negative ? Op::doesNotContain : Op::contains, compactWords(phrase), std::nullopt};
    if (!condition.isValid()) return std::nullopt;
    auto shown = shortened(*condition.text);
    return NotifyPlan{"Notify when “" + shown + (negative ? "” is no longer on this page." : "” appears on this page."), condition, std::nullopt, exact};
}

const std::set<std::string> stopWords = {"notify", "notification", "alert", "alerts", "tell", "let", "know", "when", "whenever", "once", "the", "this",
    "that", "these", "those", "and", "for", "with", "from", "page", "site", "website", "webpage", "web", "there", "its", "any", "some", "please", "will", "has", "have",
    "gets", "get", "goes", "becomes", "become", "value", "number", "amount", "content", "here", "then", "than", "them", "they", "show", "shows", "says", "say", "appears", "appear",
    "below", "under", "above", "over", "less", "more", "least", "most", "falls", "fall", "lower", "higher", "greater", "cheaper", "fewer", "exceeds", "exceed", "reaches", "still", "again",
    "just", "only", "about", "what", "are", "was", "were", "been", "being", "into", "onto", "out", "off", "you", "your", "our", "usd", "eur", "gbp", "is", "it"};
std::set<std::string> significantTerms(std::string text, const std::string& removing = "") {
    replaceAll(text, removing, " ");
    std::set<std::string> result;
    // UTF-8 bytes remain together in words; the explicit grammar is otherwise English.
    for (char& c : text) if (static_cast<unsigned char>(c) < 128 && !std::isalnum(static_cast<unsigned char>(c))) c = ' ';
    std::istringstream input(text);
    for (std::string word; input >> word;) {
        if (charCount(word) >= 3 && !stopWords.contains(word) &&
            !std::all_of(word.begin(), word.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) result.insert(word);
    }
    return result;
}
bool wantsPrice(const std::string& text) {
    return matches(R"(\b(?:price|prices|priced|cost|costs|cheaper|expensive|fare|fares|fee|fees|deal)\b|\$|€|£|¥|₹)", text);
}
bool hasCurrency(const std::string& text) { return matches(R"(\$|€|£|¥|₹|\b(?:usd|eur|gbp)\b)", text); }

struct Comparison { Op operation; std::string verb, text; double number; };
std::optional<Comparison> comparison(const std::string& lower) {
    struct Comparator { Op op; const char* pattern; const char* verb; };
    static const Comparator comparators[] = {
        {Op::atMost, R"(at most|no more than|≤|<=|(?:drops?|falls?|goes down|gets down|decreases?) to)", "is at most"},
        {Op::atLeast, R"(at least|no less than|≥|>=|(?:rises?|goes up|gets up|increases?|climbs?) to)", "is at least"},
        {Op::below, R"(below|under|less than|lower than|cheaper than|fewer than|<)", "goes below"},
        {Op::above, R"(above|over|more than|greater than|higher than|exceeds?|>)", "goes above"},
    };
    const std::string currency = R"((?:\$|€|£|¥|₹|usd|eur|gbp))";
    const std::string number = R"(([+-]?\d(?:[\d.,]*\d)?))";
    for (const auto& c : comparators) {
        if (auto groups = firstMatch("(?:^|[^A-Za-z0-9])(?:" + std::string(c.pattern) + ")\\s*" + currency + "?\\s*" + number, lower)) {
            if (auto value = NotifyPlan::parseNumber((*groups)[1])) return Comparison{c.op, c.verb, (*groups)[1], *value};
        }
    }
    if (auto groups = firstMatch(number + "\\s*" + currency + R"(?\s+or (less|lower|fewer|below|more|higher|greater|above)\b)", lower)) {
        if (auto value = NotifyPlan::parseNumber((*groups)[1])) {
            const auto& direction = (*groups)[2];
            bool above = direction == "more" || direction == "higher" || direction == "greater" || direction == "above";
            return Comparison{above ? Op::atLeast : Op::atMost, above ? "is at least" : "is at most", (*groups)[1], *value};
        }
    }
    return std::nullopt;
}
std::optional<size_t> numericCandidate(const std::string& lower, const std::string& excluding, const CandidateList& candidates) {
    auto terms = significantTerms(lower, excluding);
    bool price = wantsPrice(lower);
    int bestScore = 2;
    std::optional<size_t> best;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (charCount(c.text) > 80 || (!NotifySample{c.text, "en"}.numericValue() && !NotifySample{c.text, "de"}.numericValue())) continue;
        const auto haystack = safarium::lower(c.context + " " + c.text);
        int score = 0;
        for (const auto& term : terms) if (haystack.find(term) != std::string::npos) score += 3;
        if (price && hasCurrency(c.text)) score += 4;
        if (score > bestScore) { best = i; bestScore = score; }
        else if (score == bestScore) best.reset();
    }
    return best;
}

const std::regex timeLiteral(R"(^\d{1,2}:\d{2}(?::\d{2})?(?:\s*(?:am|pm))?$)", std::regex::icase);
const std::regex hasTimeToken(R"(\b\d{1,2}:\d{2}\b)");
std::optional<size_t> clockCandidate(const std::string& subjectLower, const CandidateList& candidates) {
    const auto subjectTerms = significantTerms(subjectLower);
    int bestScore = 0;
    std::optional<size_t> best;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (charCount(c.text) > 80) continue;
        if (!std::regex_search(c.text, hasTimeToken)) continue;
        const auto haystack = safarium::lower(c.context + " " + c.text);
        int score = 4;
        if (std::regex_match(trim(c.text), timeLiteral)) {
            score += 6;
            // Prefer a running clock over short video durations in search results.
            if (std::count(c.text.begin(), c.text.end(), ':') == 2) score += 2;
        }
        else if (charCount(c.text) <= 16) score += 2;
        for (const auto& term : subjectTerms) if (haystack.find(term) != std::string::npos) score += 3;
        if (score > bestScore) { bestScore = score; best = i; }
        else if (score == bestScore) best.reset();
    }
    return best;
}

// Parse the entire time before the numeric grammar can take just the minutes.
std::optional<NotifyPlan> clockThresholdPlan(const std::string& request, const CandidateList& candidates) {
    static const std::regex threshold(R"(\b([01]?\d|2[0-3]):([0-5]\d)\s*(am|pm)?\s+or\s+(above|later|higher|more|below|earlier|lower|less)[.!?]*$)");
    std::smatch m;
    if (!std::regex_search(request, m, threshold) || matches(negativePattern, request)) return {};
    const auto subject = trim(m.prefix().str());
    if (!matches(R"(\b(time|clock|hits?|reaches?|hitting|at)\b)", subject)) return {};
    const bool later = m[4] == "above" || m[4] == "later" || m[4] == "higher" || m[4] == "more";
    const auto target = m[1].str() + ":" + m[2].str() + (m[3].matched ? " " + m[3].str() : "");
    NotifyCondition condition{later ? Op::clockAtLeast : Op::clockAtMost, target, {}};
    return NotifyPlan{"Notify when the time is " + target + (later ? " or later." : " or earlier."),
                      condition, clockCandidate(subject, candidates), true};
}

std::optional<NotifyPlan> valueTargetPlan(const std::string& request, const std::string& lowered, const CandidateList& candidates) {
    if (matches(negativePattern, lowered)) return std::nullopt;
    const std::string cleanReq = normalizeQuotes(request);
    std::smatch match;
    static const std::array<std::regex, 2> patterns = {
        std::regex(R"(\b(?:hits?|reaches?|equals?|becomes?|turns?|changes?\s+to|updates?\s+to|switches?\s+to|reads?)\s+(.{1,120}?)\s*(?:on\s+(?:the|this)\s+(?:page|site|website))?[.!?]*$)", std::regex::icase),
        std::regex(R"(\b(?:is|at|shows?|displays?|time|clock|hitting?|reaching)\s+(\d{1,2}:\d{2}(?::\d{2})?(?:\s*(?:am|pm))?)\s*(?:on\s+(?:the|this)\s+(?:page|site|website))?[.!?]*$)", std::regex::icase),
    };
    bool matched = false;
    for (const auto& re : patterns) {
        if (std::regex_search(cleanReq, match, re)) { matched = true; break; }
    }
    if (!matched || match.size() < 2) return std::nullopt;

    std::string rawTarget = trim(match[1].str());
    auto first = rawTarget.find_first_not_of(" .,!?;\"'()[]{}");
    if (first == std::string::npos) return std::nullopt;
    rawTarget = rawTarget.substr(first, rawTarget.find_last_not_of(" .,!?;\"'()[]{}") - first + 1);
    rawTarget = compactWords(rawTarget);
    if (rawTarget.empty()) return std::nullopt;

    const std::string subject = trim(cleanReq.substr(0, size_t(match.position(0))));
    const std::string subjectLower = lower(subject);
    const std::string targetLower = lower(rawTarget);

    // 1. Time / clock literal (e.g. "time hits 00:30", "clock reaches 12:00 PM").
    if (std::regex_match(rawTarget, timeLiteral)) {
        auto best = clockCandidate(subjectLower, candidates);
        NotifyCondition cond{Op::contains, rawTarget, std::nullopt};
        if (best) {
            return NotifyPlan{"Notify when the time reaches " + rawTarget + ".", cond, best, true};
        }
        return NotifyPlan{"Notify when “" + rawTarget + "” appears on this page.", cond, std::nullopt, false};
    }

    // 2. Pure numeric target (e.g. "price hits $50", "score reaches 100", "count equals 5").
    std::string numCandidateText = rawTarget;
    for (const auto* sym : {"$", "€", "£", "¥", "₹"}) replaceAll(numCandidateText, sym, "");
    numCandidateText = trim(numCandidateText);
    if (auto num = NotifyPlan::parseNumber(numCandidateText)) {
        auto index = numericCandidate(lowered, numCandidateText, candidates);
        if (!index) return std::nullopt;
        auto curVal = NotifySample{candidates[*index].text, "en"}.numericValue();
        if (!curVal) curVal = NotifySample{candidates[*index].text, "de"}.numericValue();
        const Op op = (curVal && *curVal < *num) ? Op::atLeast : Op::atMost;
        const auto subj = wantsPrice(lowered) ? "the price" : "the value in “" + shortened(candidates[*index].text) + "”";
        return NotifyPlan{"Notify when " + subj + " reaches " + formatNumber(*num) + ".", {op, std::nullopt, *num}, index, true};
    }

    // 3. Concise literal value / status (e.g. "order status becomes Shipped", "status changes to Ready").
    for (const std::string article : {"the ", "a ", "an "}) {
        if (lower(rawTarget).starts_with(article)) rawTarget.erase(0, article.size());
    }
    rawTarget = compactWords(rawTarget);
    const std::string cleanTargetLower = lower(rawTarget);
    static const std::set<std::string> vagueTargets = {
        "it", "this", "that", "something", "anything", "different", "new", "changed", "updated",
        "available", "unavailable", "appealing", "good", "better", "worse", "cheaper", "expensive", "interesting"
    };
    size_t wordCount = 1 + size_t(std::count(rawTarget.begin(), rawTarget.end(), ' '));
    if (charCount(rawTarget) < 2 || wordCount > 4 || vagueTargets.contains(cleanTargetLower)) return std::nullopt;

    const auto subjectTerms = significantTerms(subjectLower);
    if (!subjectTerms.empty()) {
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& c = candidates[i];
            if (charCount(c.text) > 160) continue;
            const auto haystack = safarium::lower(c.context + " " + c.text);
            if (!std::all_of(subjectTerms.begin(), subjectTerms.end(), [&](const auto& term) {
                return haystack.find(term) != std::string::npos;
            })) continue;
            NotifyCondition cond{Op::contains, rawTarget, std::nullopt};
            return NotifyPlan{"Notify when “" + shortened(c.text) + "” shows “" + shortened(rawTarget) + "”.", cond, i, true};
        }
    }
    const bool hasDigit = std::any_of(rawTarget.begin(), rawTarget.end(), [](unsigned char ch) { return std::isdigit(ch); });
    if (hasDigit) {
        return textPlan(rawTarget, false, false);
    }
    return std::nullopt;
}

std::optional<NotifyPlan> stockPlan(const std::string& lower, const CandidateList& candidates) {
    if (!matches(R"(\b(?:back in stock|in stock|restock(?:ed)?|available again|becomes? available|is available|available to (?:buy|order)|can (?:buy|order) it)\b)", lower)) return std::nullopt;
    for (const std::string phrase : {"temporarily out of stock", "out of stock", "sold out", "currently unavailable", "not available", "unavailable"}) {
        for (const auto& c : candidates) {
            auto found = safarium::lower(c.text).find(phrase);
            if (found != std::string::npos) return NotifyPlan{"Notify when this item is back in stock (“" + c.text.substr(found, phrase.size()) + "” disappears).",
                {Op::doesNotContain, phrase, std::nullopt}, std::nullopt, true};
        }
    }
    return NotifyPlan{"Notify when “In stock” appears on this page.", {Op::contains, std::string("in stock"), std::nullopt}, std::nullopt, false};
}

std::optional<NotifyPlan> changePlan(const std::string& lower, const CandidateList& candidates) {
    bool movement = matches(R"(\b(?:drops?|dropped|decreases?|decreased|increases?|increased|rises?|goes (?:up|down))\b)", lower);
    if (!movement && !matches(R"(\b(?:chang(?:e|es|ed|ing)|updat(?:e|es|ed|ing)|modified|different|anything new|something new|new [A-Za-z]+)\b)", lower)) return std::nullopt;
    NotifyCondition condition{Op::changes, std::nullopt, std::nullopt};
    if (movement) {
        auto index = numericCandidate(lower, "", candidates);
        if (!index) return std::nullopt;
        auto subject = wantsPrice(lower) ? "the price" : "“" + shortened(candidates[*index].text) + "”";
        return NotifyPlan{"Notify when " + subject + " changes.", condition, index, false};
    }
    auto terms = significantTerms(lower);
    for (const auto* word : {"change", "changes", "changed", "changing", "update", "updates", "updated", "updating", "modified", "different", "anything", "something", "new", "drop", "drops", "dropped", "decrease", "decreases", "decreased", "increase", "increases", "increased", "rise", "rises", "down", "posted", "added"}) terms.erase(word);
    const bool hasNew = lower.find("new ") != std::string::npos;
    NotifyPlan page{"Notify when this page changes.", condition, std::nullopt, terms.empty() && !hasNew};
    if (terms.empty()) return page;
    for (size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        if (charCount(c.text) > 160) continue;
        auto haystack = safarium::lower(c.context + " " + c.text);
        if (!std::all_of(terms.begin(), terms.end(), [&](const auto& term) { return haystack.find(term) != std::string::npos; })) continue;
        auto remainder = safarium::lower(c.text);
        for (const auto& term : terms) replaceAll(remainder, term, "");
        if (std::count_if(remainder.begin(), remainder.end(), [](unsigned char c) { return std::isalnum(c) || c >= 128; }) < 2) continue;
        return NotifyPlan{"Notify when “" + shortened(c.text) + "” changes.", condition, i, !hasNew};
    }
    return page;
}

std::optional<std::string> mentionedPhrase(const std::string& request) {
    static const std::array patterns = {
        R"(\b(?:when|if|once)\s+(.{2,120}?)\s+(?:appears?|shows? up|(?:is|are|gets?) (?:posted|listed|mentioned|announced|added|published))\b)",
        R"(\b(?:page|site|website|it|this|that)\s+(?:(?:doesn'?t|does not|no longer|stops?)\s+)?(?:says|mentions|shows|contains|lists|includes|displays|say|mention|show|contain|list|include|display|saying|showing|listing)\s+(?:the (?:words?|text|phrase)\s+)?(.{2,120}?)\s*(?:on (?:the|this) (?:page|site|website))?[.!?]*$)"};
    static const std::set<std::string> generic = {"it", "this", "that", "something", "anything", "the page", "this page", "up", "a change", "changes"};
    for (const auto* pattern : patterns) {
        if (auto groups = firstMatch(pattern, request)) {
            auto phrase = trim((*groups)[1]);
            auto first = phrase.find_first_not_of(" .,!?:;\"'()[]{}");
            if (first == std::string::npos) continue;
            phrase = phrase.substr(first, phrase.find_last_not_of(" .,!?:;\"'()[]{}") - first + 1);
            for (const std::string article : {"the ", "a ", "an "}) if (lower(phrase).starts_with(article)) phrase.erase(0, article.size());
            if (charCount(phrase) >= 2 && !generic.contains(lower(phrase))) return phrase;
        }
    }
    return std::nullopt;
}

// Byte-oriented UTF-8 quote delimiters avoid treating the apostrophe in a contraction as a quote.
struct QuotedPhrase { std::string phrase, rest; };
std::optional<QuotedPhrase> quotedPhrase(const std::string& request) {
    const std::array<std::vector<std::string>, 2> opens = {{{"\"", "“", "„", "«"}, {"'", "‘"}}};
    const std::array<std::vector<std::string>, 2> closes = {{{"\"", "”", "»"}, {"'", "’"}}};
    for (size_t style = 0; style < opens.size(); ++style) {
        for (size_t begin = 0; begin < request.size(); ++begin) {
            if (style == 1 && begin > 0 && request[begin-1] != '(' && !std::isspace(static_cast<unsigned char>(request[begin-1]))) continue;
            for (const auto& opening : opens[style]) {
                if (request.compare(begin, opening.size(), opening) != 0) continue;
                const auto content = begin + opening.size();
                for (size_t end = content; end < request.size(); ++end) {
                    for (const auto& closing : closes[style]) {
                        if (request.compare(end, closing.size(), closing) != 0) continue;
                        auto after = end + closing.size();
                        if (style == 1 && after < request.size() && std::string(" \t\r\n.,!?;:)").find(request[after]) == std::string::npos) continue;
                        auto phrase = trim(request.substr(content, end - content));
                        if (!phrase.empty() && charCount(phrase) <= 300) return QuotedPhrase{phrase, request.substr(0, begin) + " " + request.substr(after)};
                    }
                }
            }
        }
    }
    return std::nullopt;
}

std::mutex calendarMutex;
std::tm localCalendar(double timestamp) {
    std::lock_guard lock(calendarMutex);
    auto time = std::time_t(timestamp);
    if (const auto* tm = std::localtime(&time)) return *tm;
    return {};
}
std::chrono::year_month_day localDay(double timestamp) {
    const auto tm = localCalendar(timestamp);
    using namespace std::chrono;
    return year(tm.tm_year + 1900) / month(unsigned(tm.tm_mon + 1)) / day(unsigned(tm.tm_mday));
}
double localTimestamp(std::chrono::year_month_day date, int hour, int minute) {
    std::tm tm{};
    tm.tm_year = int(date.year()) - 1900;
    tm.tm_mon = int(unsigned(date.month())) - 1;
    tm.tm_mday = int(unsigned(date.day()));
    tm.tm_hour = hour;
    tm.tm_min = minute;
    tm.tm_isdst = -1;
    std::lock_guard lock(calendarMutex);
    return double(std::mktime(&tm));
}
std::string timeLabel(int hour, int minute) {
    std::ostringstream out;
    out << std::setfill('0') << std::setw(2) << hour << ':' << std::setw(2) << minute;
    return out.str();
}

} // namespace

const NotifyTarget NotifyPlan::pageTarget{":root", "html", ""};

std::optional<double> NotifyPlan::parseNumber(const std::string& raw) {
    auto text = normalizeSpaces(raw);
    std::erase_if(text, [](unsigned char c) { return std::isspace(c); });
    const auto commas = std::count(text.begin(), text.end(), ','), dots = std::count(text.begin(), text.end(), '.');
    auto looksGrouped = [&](char separator) {
        auto pos = text.find(separator);
        auto whole = text.substr(0, pos);
        std::erase_if(whole, [](char c) { return c < '0' || c > '9'; });
        return text.size() - text.rfind(separator) - 1 == 3 && !whole.empty() && whole != "0";
    };
    if (commas && dots) {
        const bool commaDecimal = text.rfind(',') > text.rfind('.');
        std::erase(text, commaDecimal ? '.' : ',');
        if (commaDecimal) std::replace(text.begin(), text.end(), ',', '.');
    } else if (commas) {
        if (commas == 1 && !looksGrouped(',')) std::replace(text.begin(), text.end(), ',', '.');
        else std::erase(text, ',');
    } else if (dots > 1 || (dots == 1 && looksGrouped('.'))) {
        std::erase(text, '.');
    }
    return readDouble(text);
}

std::optional<NotifyPlan> NotifyPlan::make(const std::string& prompt, const std::vector<NotifyCandidate>& candidates) {
    const auto request = compactWords(prompt);
    if (request.empty()) return std::nullopt;
    if (auto quote = quotedPhrase(request)) return textPlan(quote->phrase, matches(negativePattern, normalizeQuotes(lower(quote->rest))), true);
    const auto lowered = normalizeQuotes(lower(request));
    if (auto clock = clockThresholdPlan(lowered, candidates)) return clock;
    // Never treat part of an unrecognized clock phrase as a standalone number.
    if (std::regex_search(lowered, hasTimeToken)) {
        if (auto plan = valueTargetPlan(request, lowered, candidates); plan && plan->condition.text && std::regex_match(*plan->condition.text, timeLiteral))
            return plan;
        return {};
    }
    if (auto comp = comparison(lowered)) {
        auto index = numericCandidate(lowered, comp->text, candidates);
        if (!index) return std::nullopt;
        auto subject = wantsPrice(lowered) ? "the price" : "the value in “" + shortened(candidates[*index].text) + "”";
        return NotifyPlan{"Notify when " + subject + " " + comp->verb + " " + formatNumber(comp->number) + ".", {comp->operation, std::nullopt, comp->number}, index, true};
    }
    if (auto plan = stockPlan(lowered, candidates)) return plan;
    if (auto plan = valueTargetPlan(request, lowered, candidates)) return plan;
    if (auto plan = changePlan(lowered, candidates)) return plan;
    if (auto phrase = mentionedPhrase(normalizeQuotes(request))) return textPlan(*phrase, matches(negativePattern, lowered), false);
    return std::nullopt;
}

std::optional<double> NotifySample::numericValue() const {
    auto clean = normalizeSpaces(text);
    replaceAll(clean, "−", "-");
    const auto locale = lower(language);
    const auto base = locale.substr(0, locale.find_first_of("-_"));
    std::string decimal = ".", grouping = ",";
    static const std::set<std::string> commaDecimal = {"de", "fr", "es", "it", "pt", "nl", "ru", "pl", "sv", "da", "fi", "no", "cs", "hu", "ro", "uk", "sk", "sl", "hr", "et", "lv", "lt", "el", "bg", "id", "vi"};
    static const std::set<std::string> spaceGrouped = {"fr", "ru", "pl", "sv", "fi", "no", "cs", "hu", "uk", "sk", "et", "lv", "lt", "bg"};
    if (locale.empty()) {
        if (const auto* lc = std::localeconv()) {
            if (lc->decimal_point && *lc->decimal_point) decimal = normalizeSpaces(lc->decimal_point);
            if (lc->thousands_sep && *lc->thousands_sep) grouping = normalizeSpaces(lc->thousands_sep);
        }
    } else if (locale.find("-ch") != std::string::npos || locale.find("_ch") != std::string::npos) {
        grouping = "'";
        replaceAll(clean, "’", "'");
    } else if (commaDecimal.contains(base)) {
        decimal = ",";
        grouping = spaceGrouped.contains(base) ? " " : ".";
    }
    const std::string pattern = "[+-]?(?:[0-9]{1,3}(?:" + regexEscape(grouping) + "[0-9]{3})+|[0-9]+)(?:" + regexEscape(decimal) + "[0-9]+)?";
    const std::regex regex(pattern);
    auto it = std::sregex_iterator(clean.begin(), clean.end(), regex), end = std::sregex_iterator();
    if (it == end) return std::nullopt;
    auto value = it->str();
    if (++it != end) return std::nullopt;
    replaceAll(value, grouping, "");
    replaceAll(value, decimal, ".");
    return readDouble(value);
}

bool NotifyCondition::isValid() const {
    switch (operation) {
    case Op::clockAtLeast: case Op::clockAtMost: return isMinuteClock();
    case Op::changes: return true;
    case Op::contains: case Op::doesNotContain: case Op::equals: return text && !trim(*text).empty() && text->size() <= 600;
    case Op::above: case Op::atLeast: case Op::below: case Op::atMost: return number && std::isfinite(*number);
    }
    return false;
}
namespace {
// Older automatic rules used "HH:MM:" to match a clock displaying seconds.
const std::regex clockNeedle(R"(^([01]?\d|2[0-3]):([0-5]\d)(?::([0-5]\d)?)?(?:\s*(am|pm))?$)", std::regex::icase);
const std::regex clockToken(R"(\b([01]?\d|2[0-3]):([0-5]\d)(?::([0-5]\d))?(?:\s*(am|pm))?\b)");

std::optional<int> clockMinutes(const std::smatch& clock) {
    int hour = std::stoi(clock[1]);
    if (clock[4].matched) {
        if (hour < 1 || hour > 12) return {};
        hour = hour % 12 + (clock[4] == "pm" ? 12 : 0);
    }
    return hour * 60 + std::stoi(clock[2]);
}

bool containsClock(const std::string& value, const std::smatch& needle) {
    for (auto it = std::sregex_iterator(value.begin(), value.end(), clockToken); it != std::sregex_iterator(); ++it) {
        const auto& clock = *it;
        const auto minutes = clockMinutes(clock);
        if (minutes && minutes == clockMinutes(needle) &&
            (!needle[3].matched || clock[3] == needle[3])) return true;
    }
    return false;
}
}

bool NotifyCondition::isMinuteClock() const {
    std::smatch clock;
    if ((operation != Op::contains && !isClockThreshold()) || !text) return false;
    const auto value = lower(*text);
    return std::regex_match(value, clock, clockNeedle) && !clock[3].matched && clockMinutes(clock).has_value();
}

std::optional<bool> NotifyCondition::matches(const NotifySample& sample, const std::string& previousDigest) const {
    switch (operation) {
    case Op::clockAtLeast: case Op::clockAtMost: {
        if (!text) return {};
        const auto value = lower(normalizeSpaces(sample.text)), target = lower(*text);
        std::smatch needle, clock;
        if (!std::regex_match(target, needle, clockNeedle) || !std::regex_search(value, clock, clockToken)) return {};
        const auto threshold = clockMinutes(needle), observed = clockMinutes(clock);
        if (!threshold || !observed || std::regex_search(clock.suffix().first, value.cend(), clockToken)) return {};
        return operation == Op::clockAtLeast ? *observed >= *threshold : *observed <= *threshold;
    }
    case Op::changes: return sample.digest() != previousDigest;
    case Op::contains: case Op::doesNotContain: case Op::equals: {
        if (!text) return std::nullopt;
        auto value = lower(sample.text), needle = lower(*text);
        if (operation == Op::equals) return value == needle;
        // Consume complete clock tokens so 11:10:17 cannot satisfy 10:17.
        std::smatch clock;
        if (operation == Op::contains && std::regex_match(needle, clock, clockNeedle))
            return containsClock(value, clock);
        const bool present = value.find(needle) != std::string::npos;
        return operation == Op::contains ? present : !present;
    }
    default:
        if (auto value = sample.numericValue(); value && number) {
            if (operation == Op::above) return *value > *number;
            if (operation == Op::atLeast) return *value >= *number;
            if (operation == Op::below) return *value < *number;
            if (operation == Op::atMost) return *value <= *number;
        }
        return std::nullopt;
    }
}
std::optional<NotifyEvaluation> evaluateNotify(const NotifyCondition& condition, const NotifySample& sample,
                                               const std::string& previousDigest, bool wasMatching, bool isOneOff) {
    const auto matching = condition.matches(sample, previousDigest);
    if (!matching) return std::nullopt;
    const bool fresh = isOneOff || condition.operation == Op::changes || !wasMatching;
    return NotifyEvaluation{*matching && fresh, *matching};
}

bool isNotifyPageURL(const std::string& url) {
    if (url.find_first_of(" \t\r\n") != std::string::npos) return false;
    const auto scheme = url.find("://");
    if (scheme == std::string::npos) return false;
    const auto protocol = lower(url.substr(0, scheme));
    if (protocol != "http" && protocol != "https") return false;
    const auto start = scheme + 3;
    const auto authority = url.substr(start, url.find_first_of("/?#", start) - start);
    if (authority.empty() || authority.find('@') != std::string::npos) return false;
    if (authority.front() == '[') {
        const auto close = authority.find(']');
        if (close == std::string::npos || close <= 1 || authority.substr(1, close - 1).find(':') == std::string::npos) return false;
        if (close + 1 == authority.size()) return true;
        if (authority[close + 1] != ':') return false;
        return std::all_of(authority.begin() + close + 2, authority.end(), [](unsigned char c) { return std::isdigit(c); });
    }
    const auto colon = authority.find(':');
    return colon != 0 && (colon == std::string::npos || std::all_of(authority.begin() + colon + 1, authority.end(), [](unsigned char c) { return std::isdigit(c); }));
}

bool NotifySchedule::isValid() const {
    return interval >= 1 && interval <= 999 && hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59 &&
           unit >= NotifyFrequency::minutes && unit <= NotifyFrequency::months && (!onceAt || std::isfinite(*onceAt));
}
double NotifySchedule::nextCheck(double after, double anchor) const {
    using namespace std::chrono;
    if (!isValid() || !std::isfinite(after) || !std::isfinite(anchor)) return after + 86400;
    if (onceAt) return *onceAt;
    if (unit == NotifyFrequency::minutes || unit == NotifyFrequency::hours) {
        const double duration = double(interval) * (unit == NotifyFrequency::minutes ? 60 : 3600);
        return anchor + (std::floor(std::max(0.0, after - anchor) / duration) + 1) * duration;
    }
    const auto start = localDay(anchor), today = localDay(after);
    if (!start.ok() || !today.ok()) return after + 86400;
    const int step = interval * (unit == NotifyFrequency::weeks ? 7 : 1);
    const bool monthly = unit == NotifyFrequency::months;
    const int elapsed = monthly ? (today.year() / today.month() - start.year() / start.month()).count() : int((sys_days(today) - sys_days(start)).count());
    const int first = unit == NotifyFrequency::days && interval == 1 ? 0 : 1;
    const int index = std::max(first, elapsed / step);
    auto occurrence = [&](int n) {
        year_month_day day;
        if (monthly) {
            auto month = start.year() / start.month() + months(n * step);
            auto last = year_month_day_last(month / std::chrono::last).day();
            day = month / std::min(start.day(), last);
        } else {
            day = year_month_day(sys_days(start) + days(n * step));
        }
        return localTimestamp(day, hour, minute);
    };
    const auto candidate = occurrence(index);
    return candidate > after ? candidate : occurrence(index + 1);
}
std::string notifyNextCheckLabel(double nextCheck, double now) {
    const auto local = localCalendar(nextCheck);
    const auto today = localDay(now), day = localDay(nextCheck);
    std::string date;
    if (day == today) date = "Today";
    else if (std::chrono::sys_days(day) == std::chrono::sys_days(today) + std::chrono::days(1)) date = "Tomorrow";
    else {
        char label[48]{};
        std::strftime(label, sizeof(label), today.year() == day.year() ? "%a, %b %d" : "%b %d, %Y", &local);
        date = label;
    }
    return "Next Check: " + date + " at " + timeLabel(local.tm_hour, local.tm_min);
}

std::string NotifySchedule::summary(double relativeTo) const {
    if (!isValid()) return {};
    if (relativeTo < 0) relativeTo = double(std::time(nullptr));
    if (onceAt) {
        auto local = localCalendar(*onceAt);
        auto label = timeLabel(local.tm_hour, local.tm_min);
        auto today = localDay(relativeTo), moment = localDay(*onceAt);
        if (today == moment) return "Check once today at approximately " + label;
        if (std::chrono::sys_days(moment) == std::chrono::sys_days(today) + std::chrono::days(1)) return "Check once tomorrow at approximately " + label;
        char date[64]{};
        std::strftime(date, sizeof(date), today.year() == moment.year() ? "%a %b %d" : "%a %b %d %Y", &local);
        return std::string("Check once on ") + date + " at approximately " + label;
    }
    const auto label = " at approximately " + timeLabel(hour, minute);
    if (interval == 1) {
        switch (unit) {
        case NotifyFrequency::minutes: return "Check every minute";
        case NotifyFrequency::hours: return "Check every hour";
        case NotifyFrequency::days: return "Check daily" + label;
        case NotifyFrequency::weeks: return "Check weekly" + label;
        case NotifyFrequency::months: return "Check monthly" + label;
        }
    }
    const char* units[] = {"minutes", "hours", "days", "weeks", "months"};
    auto cadence = "Check every " + std::to_string(interval) + " " + units[static_cast<int>(unit)];
    return unit == NotifyFrequency::minutes || unit == NotifyFrequency::hours ? cadence : cadence + label;
}

std::string NotifySample::digest() const { return digest(text); }

std::string NotifySample::digest(const std::string& text) {
    // SHA-256 of the exact UTF-8 sample, formatted as lowercase hexadecimal.
    constexpr std::array<uint32_t, 64> k = {0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
    std::array<uint32_t, 8> state = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    std::vector<uint8_t> data(text.begin(), text.end());
    const auto bits = uint64_t(data.size()) * 8;
    data.push_back(0x80);
    while (data.size() % 64 != 56) data.push_back(0);
    for (int shift = 56; shift >= 0; shift -= 8) data.push_back(uint8_t(bits >> shift));
    for (size_t offset = 0; offset < data.size(); offset += 64) {
        std::array<uint32_t, 64> words{};
        for (size_t i = 0; i < 16; ++i) {
            for (size_t j = 0; j < 4; ++j) words[i] = (words[i] << 8) | data[offset + i * 4 + j];
        }
        for (size_t i = 16; i < 64; ++i) {
            const auto x = words[i-15], y = words[i-2];
            const auto s0 = std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3);
            const auto s1 = std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10);
            words[i] = words[i-16] + s0 + words[i-7] + s1;
        }
        auto [a, b, c, d, e, f, g, h] = state;
        for (size_t i = 0; i < 64; ++i) {
            const auto s1 = std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25);
            const auto ch = (e & f) ^ (~e & g);
            const auto t1 = h + s1 + ch + k[i] + words[i];
            const auto s0 = std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22);
            const auto maj = (a & b) ^ (a & c) ^ (b & c);
            const auto t2 = s0 + maj;
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }
    std::ostringstream hex;
    hex << std::hex << std::setfill('0');
    for (auto word : state) hex << std::setw(8) << word;
    return hex.str();
}

} // namespace safarium
