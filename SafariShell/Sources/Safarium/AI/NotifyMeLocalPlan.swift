import Foundation

/// Reads common alert descriptions (quoted text, numeric thresholds, stock status, page or value changes)
/// into a deterministic page check, so most alerts work without an AI provider.
struct NotifyMeLocalPlan: Equatable {
    enum Scope: Equatable {
        case page
        case element(Int)
    }

    let summary: String
    let condition: NotifyMeCondition
    let scope: Scope
    /// False when the description was read loosely; an AI provider, when one is set up, interprets those instead.
    let isExact: Bool

    /// Reads the whole page's visible text instead of one element.
    static let pageTarget = NotifyMeTarget(selector: ":root", tag: "html", context: "")

    static func make(_ prompt: String, candidates: [NotifyMePage.Candidate]) -> Self? {
        let request = prompt.split(whereSeparator: \.isWhitespace).joined(separator: " ")
        guard !request.isEmpty else { return nil }

        if let quoted = quotedPhrase(in: request) {
            let rest = request.replacingOccurrences(of: quoted.match, with: " ").lowercased()
            return textPlan(quoted.phrase, negative: matches(negativePattern, rest), exact: true)
        }
        let lower = request.lowercased()
        if comparison(in: lower) != nil {
            // A threshold needs its number on the page; never widen it into a looser check.
            return numericPlan(lower, candidates: candidates)
        }
        if let plan = stockPlan(lower, candidates: candidates) { return plan }
        if let plan = changePlan(lower, candidates: candidates) { return plan }
        if let phrase = mentionedPhrase(in: request) {
            return textPlan(phrase, negative: matches(negativePattern, lower), exact: false)
        }
        return nil
    }

    // MARK: - Text

    private static let negativePattern = #"\b(?:disappears?|goes away|is gone|gets removed|is removed|no longer|stops? (?:showing|saying|appearing|being)|(?:doesn['’]?t|does not|isn['’]?t|is not|not) (?:say|says|show|shows|contain|contains|mention|mentions|list|lists|appear|include|includes|display|displays))\b"#

    private static func quotedPhrase(in text: String) -> (phrase: String, match: String)? {
        let patterns = [
            #"["“„«]\s*([^"“”„«»]{1,300}?)\s*["”»]"#,
            #"(?:^|(?<=[\s(]))['‘]([^'‘’]{1,300}?)['’](?=$|[\s.,!?;:)])"#
        ]
        for pattern in patterns {
            if let groups = firstMatch(pattern, in: text), groups.count > 1 {
                let phrase = groups[1].trimmingCharacters(in: .whitespacesAndNewlines)
                if !phrase.isEmpty { return (phrase, groups[0]) }
            }
        }
        return nil
    }

    private static func mentionedPhrase(in text: String) -> String? {
        let patterns = [
            #"\b(?:when|if|once)\s+(.{2,120}?)\s+(?:appears?|shows? up|(?:is|are|gets?) (?:posted|listed|mentioned|announced|added|published))\b"#,
            #"\b(?:page|site|website|it|this|that)\s+(?:(?:doesn['’]?t|does not|no longer|stops?)\s+)?(?:says|mentions|shows|contains|lists|includes|displays|say|mention|show|contain|list|include|display|saying|showing|listing)\s+(?:the (?:words?|text|phrase)\s+)?(.{2,120}?)\s*(?:on (?:the|this) (?:page|site|website))?[.!?]*$"#
        ]
        let generic: Set<String> = ["it", "this", "that", "something", "anything", "the page", "this page", "up", "a change", "changes"]
        for pattern in patterns {
            guard let groups = firstMatch(pattern, in: text), groups.count > 1 else { continue }
            var phrase = groups[1].trimmingCharacters(in: .whitespacesAndNewlines.union(.punctuationCharacters))
            for article in ["the ", "a ", "an "] where phrase.lowercased().hasPrefix(article) {
                phrase = String(phrase.dropFirst(article.count))
            }
            if phrase.count >= 2, !generic.contains(phrase.lowercased()) { return phrase }
        }
        return nil
    }

    private static func textPlan(_ phrase: String, negative: Bool, exact: Bool) -> Self? {
        let text = phrase.split(whereSeparator: \.isWhitespace).joined(separator: " ")
        let condition = NotifyMeCondition(operation: negative ? .doesNotContain : .contains, text: text, number: nil)
        guard condition.isValid else { return nil }
        let shown = short(text)
        let summary = negative ? "Notify when “\(shown)” is no longer on this page." : "Notify when “\(shown)” appears on this page."
        return Self(summary: summary, condition: condition, scope: .page, isExact: exact)
    }

    // MARK: - Numbers

    private static let comparators: [(operation: NotifyMeCondition.Operation, pattern: String, verb: String)] = [
        (.atMost, #"at most|no more than|≤|<=|(?:drops?|falls?|goes down|gets down|decreases?) to"#, "is at most"),
        (.atLeast, #"at least|no less than|≥|>=|(?:rises?|goes up|gets up|increases?|climbs?) to"#, "is at least"),
        (.below, #"below|under|less than|lower than|cheaper than|fewer than|<"#, "goes below"),
        (.above, #"above|over|more than|greater than|higher than|exceeds?|>"#, "goes above")
    ]
    private static let currencyPattern = #"(?:[$€£¥₹]|usd|eur|gbp)"#
    private static let numberPattern = #"([+-]?\d(?:[\d.,\x{00A0}\x{202F}]*\d)?)"#

    private static func comparison(in lower: String) -> (operation: NotifyMeCondition.Operation, verb: String, number: Double, text: String)? {
        for comparator in comparators {
            let pattern = #"(?:^|(?<![\p{L}\d]))(?:"# + comparator.pattern + #")\s*"# + currencyPattern + #"?\s*"# + numberPattern
            if let groups = firstMatch(pattern, in: lower), let number = parseNumber(groups[1]) {
                return (comparator.operation, comparator.verb, number, groups[1])
            }
        }
        let postfix = numberPattern + #"\s*"# + currencyPattern + #"?\s+or (less|lower|fewer|below|more|higher|greater|above)\b"#
        if let groups = firstMatch(postfix, in: lower), let number = parseNumber(groups[1]) {
            let lowerBound = ["more", "higher", "greater", "above"].contains(groups[2])
            return (lowerBound ? .atLeast : .atMost, lowerBound ? "is at least" : "is at most", number, groups[1])
        }
        return nil
    }

    static func parseNumber(_ raw: String) -> Double? {
        var text = raw.filter { !$0.isWhitespace }
        let commas = text.filter { $0 == "," }.count
        let dots = text.filter { $0 == "." }.count
        if commas > 0, dots > 0 {
            let commaIsDecimal = text.lastIndex(of: ",")! > text.lastIndex(of: ".")!
            text = text.replacingOccurrences(of: commaIsDecimal ? "." : ",", with: "")
            if commaIsDecimal { text = text.replacingOccurrences(of: ",", with: ".") }
        } else if commas > 0 {
            let digitsAfter = text.distance(from: text.lastIndex(of: ",")!, to: text.endIndex) - 1
            text = commas == 1 && !looksGrouped(text, separator: ",", digitsAfter: digitsAfter)
                ? text.replacingOccurrences(of: ",", with: ".") : text.replacingOccurrences(of: ",", with: "")
        } else if dots > 1 {
            text = text.replacingOccurrences(of: ".", with: "")
        } else if dots == 1 {
            let digitsAfter = text.distance(from: text.lastIndex(of: ".")!, to: text.endIndex) - 1
            if looksGrouped(text, separator: ".", digitsAfter: digitsAfter) { text = text.replacingOccurrences(of: ".", with: "") }
        }
        return Double(text).flatMap { $0.isFinite ? $0 : nil }
    }

    /// "1,000" and "1.000" group thousands; "0.125" and "12,5" carry decimals.
    private static func looksGrouped(_ text: String, separator: Character, digitsAfter: Int) -> Bool {
        let whole = text.split(separator: separator, maxSplits: 1).first.map { $0.filter(\.isNumber) } ?? ""
        return digitsAfter == 3 && !whole.isEmpty && whole != "0"
    }

    private static func wantsPrice(_ lower: String) -> Bool {
        matches(#"\b(?:price|prices|priced|cost|costs|cheaper|expensive|fare|fares|fee|fees|deal)\b|[$€£¥₹]"#, lower)
    }

    private static func hasCurrency(_ text: String) -> Bool {
        matches(#"[$€£¥₹]|\b(?:usd|eur|gbp|try|tl)\b"#, text.lowercased())
    }

    private static func hasSingleNumber(_ text: String) -> Bool {
        // Candidates carry no language; accept the value if either decimal convention reads exactly one number.
        NotifyMeSample(text: text, language: "en").numericValue != nil ||
            NotifyMeSample(text: text, language: "de").numericValue != nil
    }

    /// The short, single-number element that best matches the request's words (and a currency for price requests).
    private static func numericCandidate(_ lower: String, excluding numberText: String?,
                                         candidates: [NotifyMePage.Candidate]) -> Int? {
        let terms = significantTerms(lower, removing: numberText)
        let price = wantsPrice(lower)
        var best: (index: Int, score: Int)?
        for (index, candidate) in candidates.enumerated() where candidate.text.count <= 80 && hasSingleNumber(candidate.text) {
            let haystack = (candidate.context + " " + candidate.text).lowercased()
            var score = terms.count(where: { haystack.contains($0) }) * 3
            if price && hasCurrency(candidate.text) { score += 4 }
            if score > (best?.score ?? 2) { best = (index, score) }
        }
        return best?.index
    }

    private static func numericPlan(_ lower: String, candidates: [NotifyMePage.Candidate]) -> Self? {
        guard let comparison = comparison(in: lower),
              let index = numericCandidate(lower, excluding: comparison.text, candidates: candidates) else { return nil }
        let subject = wantsPrice(lower) ? "the price" : "the value in “\(short(candidates[index].text))”"
        let summary = "Notify when \(subject) \(comparison.verb) \(format(comparison.number))."
        return Self(summary: summary,
                    condition: NotifyMeCondition(operation: comparison.operation, text: nil, number: comparison.number),
                    scope: .element(index), isExact: true)
    }

    private static func format(_ number: Double) -> String {
        number.formatted(.number.precision(.fractionLength(0...4)).grouping(.never).locale(Locale(identifier: "en_US_POSIX")))
    }

    // MARK: - Stock

    private static let unavailablePhrases = [
        "temporarily out of stock", "out of stock", "sold out", "currently unavailable", "not available", "unavailable"
    ]

    private static func stockPlan(_ lower: String, candidates: [NotifyMePage.Candidate]) -> Self? {
        guard matches(#"\b(?:back in stock|in stock|restock(?:ed)?|available again|becomes? available|is available|available to (?:buy|order)|can (?:buy|order) it)\b"#, lower) else { return nil }
        for phrase in unavailablePhrases {
            for candidate in candidates {
                guard let range = candidate.text.range(of: phrase, options: .caseInsensitive) else { continue }
                let shown = String(candidate.text[range])
                return Self(summary: "Notify when this item is back in stock (“\(shown)” disappears).",
                            condition: NotifyMeCondition(operation: .doesNotContain, text: phrase, number: nil),
                            scope: .page, isExact: true)
            }
        }
        return Self(summary: "Notify when “In stock” appears on this page.",
                    condition: NotifyMeCondition(operation: .contains, text: "in stock", number: nil),
                    scope: .page, isExact: false)
    }

    // MARK: - Changes

    private static let changeWords: Set<String> = [
        "change", "changes", "changed", "changing", "update", "updates", "updated", "updating", "modified", "different",
        "anything", "something", "new", "drop", "drops", "dropped", "decrease", "decreases", "decreased", "increase",
        "increases", "increased", "rise", "rises", "down", "posted", "added"
    ]

    private static func changePlan(_ lower: String, candidates: [NotifyMePage.Candidate]) -> Self? {
        let movement = matches(#"\b(?:drops?|dropped|decreases?|decreased|increases?|increased|rises?|goes (?:up|down))\b"#, lower)
        guard movement || matches(#"\b(?:chang(?:e|es|ed|ing)|updat(?:e|es|ed|ing)|modified|different|anything new|something new|new [\p{L}]+)\b"#, lower) else {
            return nil
        }
        if movement {
            guard let index = numericCandidate(lower, excluding: nil, candidates: candidates) else { return nil }
            let subject = wantsPrice(lower) ? "the price" : "“\(short(candidates[index].text))”"
            return Self(summary: "Notify when \(subject) changes.",
                        condition: NotifyMeCondition(operation: .changes, text: nil, number: nil),
                        scope: .element(index), isExact: false)
        }
        let terms = significantTerms(lower, removing: nil).subtracting(changeWords)
        let pagePlan = Self(summary: "Notify when this page changes.",
                            condition: NotifyMeCondition(operation: .changes, text: nil, number: nil),
                            scope: .page, isExact: terms.isEmpty && !lower.contains("new "))
        guard !terms.isEmpty else { return pagePlan }
        // A short labeled value ("Status: Shipped", "Posts (12)") that names every term, not a bare heading.
        for (index, candidate) in candidates.enumerated() where candidate.text.count <= 160 {
            let haystack = (candidate.context + " " + candidate.text).lowercased()
            guard terms.allSatisfy({ haystack.contains($0) }) else { continue }
            var remainder = candidate.text.lowercased()
            for term in terms { remainder = remainder.replacingOccurrences(of: term, with: "") }
            guard remainder.filter({ $0.isLetter || $0.isNumber }).count >= 2 else { continue }
            return Self(summary: "Notify when “\(short(candidate.text))” changes.",
                        condition: NotifyMeCondition(operation: .changes, text: nil, number: nil),
                        scope: .element(index), isExact: !lower.contains("new "))
        }
        return pagePlan
    }

    // MARK: - Helpers

    private static let stopWords: Set<String> = [
        "notify", "notification", "alert", "alerts", "tell", "let", "know", "when", "whenever", "once", "the", "this",
        "that", "these", "those", "and", "for", "with", "from", "page", "site", "website", "webpage", "web", "there",
        "its", "any", "some", "please", "will", "has", "have", "gets", "get", "goes", "becomes", "become", "value",
        "number", "amount", "content", "here", "then", "than", "them", "they", "show", "shows", "says", "say",
        "appears", "appear", "below", "under", "above", "over", "less", "more", "least", "most", "falls", "fall",
        "lower", "higher", "greater", "cheaper", "fewer", "exceeds", "exceed", "reaches", "still", "again", "just",
        "only", "about", "what", "are", "was", "were", "been", "being", "into", "onto", "out", "off", "you", "your",
        "our", "usd", "eur", "gbp", "try", "is", "it"
    ]

    private static func significantTerms(_ lower: String, removing numberText: String?) -> Set<String> {
        let text = numberText.map { lower.replacingOccurrences(of: $0, with: " ") } ?? lower
        return Set(text.split(whereSeparator: { !$0.isLetter && !$0.isNumber })
            .map(String.init)
            .filter { $0.count >= 3 && !stopWords.contains($0) && !$0.allSatisfy(\.isNumber) })
    }

    private static func short(_ text: String) -> String {
        let clean = text.split(whereSeparator: \.isWhitespace).joined(separator: " ")
        return clean.count <= 60 ? clean : String(clean.prefix(59)) + "…"
    }

    private static func matches(_ pattern: String, _ text: String) -> Bool {
        firstMatch(pattern, in: text) != nil
    }

    private static func firstMatch(_ pattern: String, in text: String) -> [String]? {
        guard let regex = try? NSRegularExpression(pattern: pattern, options: [.caseInsensitive]),
              let match = regex.firstMatch(in: text, range: NSRange(text.startIndex..., in: text)) else { return nil }
        return (0..<match.numberOfRanges).map { index in
            Range(match.range(at: index), in: text).map { String(text[$0]) } ?? ""
        }
    }
}
