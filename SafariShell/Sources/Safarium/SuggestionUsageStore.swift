import Foundation

/// Adaptive, on-device habit learner for address bar URL and search suggestions.
/// Tracks explicit omnibox picks, passive browsing affinity, search-vs-URL intent per prefix,
/// and past search queries (including searches harvested from search-engine result URLs).
/// Uses exponential time decay + competitive demotion so changing habits shift rankings quickly,
/// and persists compactly under `~/Library/Application Support/Safarium/suggestion-usage.json`.
final class SuggestionUsageStore {
    static let shared = SuggestionUsageStore()

    struct UsageEntry: Codable {
        var score: Double
        var count: Int
        var lastSelected: TimeInterval
        var displayURL: String
        var title: String
    }

    struct IntentBalance: Codable {
        var urlScore: Double
        var searchScore: Double
        var lastUpdated: TimeInterval
    }

    private struct StoreData: Codable {
        var version: Int = 2
        /// Typed prefix (lowercased, trimmed) -> [canonicalURLKey: UsageEntry]
        var prefixURLStats: [String: [String: UsageEntry]] = [:]
        /// Global URL affinity per canonicalURLKey (explicit selections + passive visits)
        var urlStats: [String: UsageEntry] = [:]
        /// Global domain affinity per normalized host
        var domainStats: [String: UsageEntry] = [:]
        /// Typed prefix -> [searchQueryLower: UsageEntry]
        var prefixSearchStats: [String: [String: UsageEntry]] = [:]
        /// Global search history per lowercased query (displayURL stores original casing)
        var searchStats: [String: UsageEntry] = [:]
        /// Typed prefix -> decayed URL vs Search selection balance
        var prefixIntentStats: [String: IntentBalance] = [:]

        enum CodingKeys: String, CodingKey {
            case version
            case prefixURLStats
            case urlStats
            case domainStats
            case prefixSearchStats
            case searchStats
            case prefixIntentStats
        }

        init() {}

        init(from decoder: Decoder) throws {
            let c = try decoder.container(keyedBy: CodingKeys.self)
            version = try c.decodeIfPresent(Int.self, forKey: .version) ?? 1
            prefixURLStats = try c.decodeIfPresent([String: [String: UsageEntry]].self, forKey: .prefixURLStats) ?? [:]
            urlStats = try c.decodeIfPresent([String: UsageEntry].self, forKey: .urlStats) ?? [:]
            domainStats = try c.decodeIfPresent([String: UsageEntry].self, forKey: .domainStats) ?? [:]
            prefixSearchStats = try c.decodeIfPresent([String: [String: UsageEntry]].self, forKey: .prefixSearchStats) ?? [:]
            searchStats = try c.decodeIfPresent([String: UsageEntry].self, forKey: .searchStats) ?? [:]
            prefixIntentStats = try c.decodeIfPresent([String: IntentBalance].self, forKey: .prefixIntentStats) ?? [:]
        }
    }

    struct LearnedBoost {
        let totalScore: Double
        let hasStrongPrefixMatch: Bool
        let isStrongDomainHabit: Bool
        let prefersSearchOverURL: Bool

        static let zero = LearnedBoost(
            totalScore: 0,
            hasStrongPrefixMatch: false,
            isStrongDomainHabit: false,
            prefersSearchOverURL: false
        )
    }

    struct LearnedURLCandidate {
        let url: URL
        let urlKey: String
        let title: String
        let count: Int
        let lastSelected: Date
    }

    /// 14-day half-life so recent usage shifts naturally overtake older habits.
    private static let halfLifeSeconds: TimeInterval = 14.0 * 86_400.0
    private static let competitiveDecayFactor: Double = 0.80
    private static let maxPrefixBuckets = 500
    private static let maxEntriesPerPrefix = 8
    private static let maxGlobalURLs = 700
    private static let maxGlobalDomains = 300
    private static let maxSearchPrefixBuckets = 300
    private static let maxGlobalSearches = 300
    private static let maxIntentBuckets = 400

    private static let trackingQueryParamPrefixes = ["utm_"]
    private static let trackingQueryParamExact: Set<String> = [
        "fbclid", "gclid", "msclkid", "dclid", "yclid",
        "mc_cid", "mc_eid", "ref_src", "ref_url", "igshid",
        "si", "_hsenc", "_hsmi", "spm", "ved", "ei", "gs_lcrp", "oq", "sourceid", "sclient"
    ]

    private static let lowQualityHosts: Set<String> = [
        "accounts.google.com", "accounts.youtube.com",
        "login.microsoftonline.com", "login.live.com",
        "appleid.apple.com", "idmsa.apple.com",
        "auth0.com", "t.co", "l.facebook.com", "lm.facebook.com",
        "l.instagram.com", "out.reddit.com", "click.redditmail.com",
        "safelinks.protection.outlook.com",
        "i.redd.it", "preview.redd.it", "v.redd.it", "external-preview.redd.it",
        "pbs.twimg.com", "video.twimg.com",
        "cdn.discordapp.com", "media.discordapp.net",
        "lh3.googleusercontent.com", "avatars.githubusercontent.com"
    ]

    private static let lowQualityPathSegments: Set<String> = [
        "oauth", "oauth2", "authorize", "signin", "sign-in",
        "login", "log-in", "logout", "signout", "sign-out",
        "sso", "saml", "callback", "auth-callback", "consent",
        "checksession", "2fa", "mfa", "challenge", "aclk", "imgres", "sorry"
    ]

    private static let staticAssetExtensions: Set<String> = [
        "png", "jpg", "jpeg", "gif", "webp", "svg", "ico", "bmp", "avif",
        "woff", "woff2", "ttf", "otf", "css", "js", "mjs", "map",
        "mp4", "m4s", "webm", "m3u8"
    ]

    private let lock = NSLock()
    private var data = StoreData()
    private let fileURL: URL
    private let saveQueue = DispatchQueue(label: "com.safarium.suggestion-usage.save", qos: .utility)
    private var pendingSaveWorkItem: DispatchWorkItem?

    private init() {
        let appSupport = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first
            ?? FileManager.default.temporaryDirectory
        let dir = appSupport.appendingPathComponent("Safarium", isDirectory: true)
        try? FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
        self.fileURL = dir.appendingPathComponent("suggestion-usage.json")
        loadFromDisk()
    }

    init(fileURL: URL) {
        self.fileURL = fileURL
        loadFromDisk()
    }

    // MARK: - URL Classification & Canonicalization

    /// Strips tracking query parameters (`utm_*`, `fbclid`, `gclid`, `si`, etc.) while preserving
    /// meaningful parameters (`v`, `q`, `id`, `page`, `tab`, etc.).
    static func canonicalURL(_ url: URL) -> URL {
        guard var comps = URLComponents(url: url, resolvingAgainstBaseURL: false),
              let items = comps.queryItems, !items.isEmpty else {
            return url
        }
        let kept = items.filter { item in
            let name = item.name.lowercased()
            if trackingQueryParamExact.contains(name) { return false }
            if trackingQueryParamPrefixes.contains(where: { name.hasPrefix($0) }) { return false }
            return true
        }
        if kept.count == items.count { return url }
        comps.queryItems = kept.isEmpty ? nil : kept
        return comps.url ?? url
    }

    /// Canonical key used consistently for storage, lookup, and deduplication.
    /// Lowercases host & path, removes a single leading `www.`, preserves non-default ports,
    /// strips trailing slashes on paths (omitting `/` for root URLs), and removes tracking params.
    static func normalizeURLKey(_ url: URL) -> String {
        let cleaned = canonicalURL(url)
        guard let comps = URLComponents(url: cleaned, resolvingAgainstBaseURL: false),
              let rawHost = comps.host?.lowercased(), !rawHost.isEmpty else {
            return cleaned.absoluteString.lowercased()
        }
        let cleanHost = (rawHost.hasPrefix("www.") && rawHost.count > 4)
            ? String(rawHost.dropFirst(4))
            : rawHost
        let defaultPort: Int? = {
            switch comps.scheme?.lowercased() {
            case "http": return 80
            case "https": return 443
            default: return nil
            }
        }()
        let portStr = comps.port.flatMap { $0 == defaultPort ? nil : ":\($0)" } ?? ""
        var path = comps.path.lowercased()
        while path.count > 1 && path.hasSuffix("/") {
            path.removeLast()
        }
        if path == "/" { path = "" }
        let query = comps.query.flatMap { $0.isEmpty ? nil : "?\($0)" } ?? ""
        return "\(cleanHost)\(portStr)\(path)\(query)"
    }

    /// Extracts the clean search query from known web search engine result URLs so they can feed
    /// past-search suggestions rather than polluting URL/History suggestions.
    static func extractedSearchQuery(from url: URL) -> String? {
        guard let comps = URLComponents(url: url, resolvingAgainstBaseURL: false),
              let rawHost = comps.host?.lowercased(), !rawHost.isEmpty else {
            return nil
        }
        let host = rawHost.hasPrefix("www.") ? String(rawHost.dropFirst(4)) : rawHost
        let path = comps.path.lowercased()
        let items = comps.queryItems ?? []

        func param(_ name: String) -> String? {
            guard let raw = items.first(where: { $0.name.lowercased() == name })?.value else { return nil }
            let clean = raw
                .replacingOccurrences(of: "+", with: " ")
                .trimmingCharacters(in: .whitespacesAndNewlines)
            guard !clean.isEmpty, clean.count <= 120 else { return nil }
            let lower = clean.lowercased()
            if lower.hasPrefix("http://") || lower.hasPrefix("https://") { return nil }
            return clean
        }

        if (host == "google.com" || host.hasPrefix("google.")), path == "/search" || path == "/search/" {
            return param("q")
        }
        if host == "duckduckgo.com", path.isEmpty || path == "/" {
            return param("q")
        }
        if host == "bing.com", path == "/search" || path == "/search/" {
            return param("q")
        }
        if host == "search.yahoo.com", path.hasPrefix("/search") {
            return param("p")
        }
        if host == "ecosia.org", path.hasPrefix("/search") {
            return param("q")
        }
        if host == "kagi.com", path.hasPrefix("/search") {
            return param("q")
        }
        if host == "perplexity.ai", path.hasPrefix("/search") {
            return param("q")
        }
        return nil
    }

    /// True for noisy URLs (search results, OAuth/login/redirect hops, raw CDN assets) that should
    /// not crowd out real destinations unless the user explicitly types that host or keyword.
    static func isLowQualitySuggestionURL(_ url: URL) -> Bool {
        if extractedSearchQuery(from: url) != nil { return true }
        guard let comps = URLComponents(url: url, resolvingAgainstBaseURL: false),
              let rawHost = comps.host?.lowercased(), !rawHost.isEmpty else {
            return true
        }
        let host = rawHost.hasPrefix("www.") ? String(rawHost.dropFirst(4)) : rawHost
        if lowQualityHosts.contains(host) { return true }
        if host.hasPrefix("auth.") || host.hasPrefix("sso.") || host.hasPrefix("login.") || host.hasPrefix("signin.") || host.hasPrefix("id.") {
            return true
        }

        let path = comps.path.lowercased()
        // Google redirect / click wrapper or YouTube search results page
        if (host == "google.com" || host.hasPrefix("google.")) && (path == "/url" || path.hasPrefix("/url/") || path == "/webhp") {
            return true
        }
        if host == "youtube.com" && (path == "/results" || path == "/redirect") {
            return true
        }

        let segments = path.split(separator: "/").map(String.init)
        if !segments.isEmpty {
            if segments.contains(where: { lowQualityPathSegments.contains($0) }) {
                return true
            }
            if let last = segments.last, let dot = last.lastIndex(of: ".") {
                let ext = String(last[last.index(after: dot)...])
                if staticAssetExtensions.contains(ext) {
                    return true
                }
            }
        }
        return false
    }

    // MARK: - Recording

    func recordURLSelection(query: String, url: URL, title: String, isPrivate: Bool, now: Date = Date()) {
        guard !isPrivate else { return }
        guard let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https" else { return }

        // If user navigated to a search-engine results URL, learn the search query instead of a raw /search URL.
        if let extracted = Self.extractedSearchQuery(from: url) {
            recordSearchSelection(query: query.isEmpty ? extracted : query, searchQuery: extracted, isPrivate: false, now: now)
            return
        }

        let cleanQuery = Self.normalizeQuery(query)
        let domain = Self.normalizedHost(for: url)
        if Self.isLowQualitySuggestionURL(url) && (cleanQuery.isEmpty || (!domain.isEmpty && !cleanQuery.contains(domain))) {
            return
        }

        let canonical = Self.canonicalURL(url)
        let urlKey = Self.normalizeURLKey(canonical)
        guard !urlKey.isEmpty else { return }

        let cleanTitle = Self.sanitizedTitle(title, domain: domain)
        let nowTs = now.timeIntervalSince1970
        let globalWeight: Double = cleanQuery.isEmpty ? 0.65 : 1.0

        lock.lock()
        defer { lock.unlock() }

        // 1. Update global URL & domain stats
        bumpEntry(in: &data.urlStats, key: urlKey, weight: globalWeight, displayURL: canonical.absoluteString, title: cleanTitle, now: nowTs)
        if !domain.isEmpty {
            bumpEntry(in: &data.domainStats, key: domain, weight: globalWeight, displayURL: domain, title: "", now: nowTs)
        }

        // 2. Update prefix -> URL stats (exact typed query + shorter prefixes so typing "g" or "gi" learns too)
        if !cleanQuery.isEmpty {
            let maxPrefixLen = min(cleanQuery.count, 24)
            let truncated = String(cleanQuery.prefix(maxPrefixLen))

            for len in 1...truncated.count {
                let prefix = String(truncated.prefix(len))
                let isExact = (len == truncated.count)
                let weight: Double = isExact ? 1.0 : (len >= 2 ? 0.65 : 0.45)

                var bucket = data.prefixURLStats[prefix] ?? [:]
                let decayFactor = isExact ? Self.competitiveDecayFactor : 0.90
                for (otherKey, var otherEntry) in bucket where otherKey != urlKey {
                    let current = Self.decayedValue(otherEntry.score, lastSelected: otherEntry.lastSelected, now: nowTs)
                    otherEntry.score = current * decayFactor
                    otherEntry.lastSelected = nowTs
                    bucket[otherKey] = otherEntry
                }
                bumpEntry(in: &bucket, key: urlKey, weight: weight, displayURL: canonical.absoluteString, title: cleanTitle, now: nowTs)
                Self.trimBucket(&bucket, maxCount: Self.maxEntriesPerPrefix, now: nowTs)
                data.prefixURLStats[prefix] = bucket

                bumpIntent(prefix: prefix, isURL: true, weight: isExact ? 1.0 : 0.45, now: nowTs)
            }

            // Gently demote competing search entries for this exact prefix since the user chose a URL
            if var searchBucket = data.prefixSearchStats[truncated] {
                for (k, var entry) in searchBucket {
                    entry.score = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs) * 0.85
                    entry.lastSelected = nowTs
                    searchBucket[k] = entry
                }
                data.prefixSearchStats[truncated] = searchBucket
            }
        }

        pruneIfNeeded(now: nowTs)
        scheduleSave()
    }

    /// Lightweight habit recording for passive browsing visits (links clicked inside pages, bookmarks,
    /// etc.) so everyday browsing naturally improves suggestion ranking and harvests past searches.
    func recordPassiveVisit(url: URL, title: String, isPrivate: Bool, now: Date = Date()) {
        guard !isPrivate else { return }
        guard let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https" else { return }

        if let extracted = Self.extractedSearchQuery(from: url) {
            recordSearchSelection(query: extracted, searchQuery: extracted, isPrivate: false, weight: 0.70, now: now)
            return
        }
        guard !Self.isLowQualitySuggestionURL(url) else { return }

        let canonical = Self.canonicalURL(url)
        let urlKey = Self.normalizeURLKey(canonical)
        guard !urlKey.isEmpty else { return }
        let domain = Self.normalizedHost(for: canonical)
        let cleanTitle = Self.sanitizedTitle(title, domain: domain)
        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        bumpEntry(in: &data.urlStats, key: urlKey, weight: 0.25, displayURL: canonical.absoluteString, title: cleanTitle, now: nowTs)
        if !domain.isEmpty {
            bumpEntry(in: &data.domainStats, key: domain, weight: 0.20, displayURL: domain, title: "", now: nowTs)
        }
        pruneIfNeeded(now: nowTs)
        scheduleSave()
    }

    /// Updates the stored page title for an already-recorded URL once the document title arrives,
    /// without inflating visit counts or scores.
    func updateStoredTitle(url: URL, title: String, isPrivate: Bool) {
        guard !isPrivate, let scheme = url.scheme?.lowercased(), scheme == "http" || scheme == "https" else { return }
        let domain = Self.normalizedHost(for: url)
        let cleanTitle = Self.sanitizedTitle(title, domain: domain)
        guard !cleanTitle.isEmpty else { return }
        let urlKey = Self.normalizeURLKey(url)
        guard !urlKey.isEmpty else { return }

        lock.lock()
        defer { lock.unlock() }

        var changed = false
        if var entry = data.urlStats[urlKey], entry.title != cleanTitle {
            entry.title = cleanTitle
            data.urlStats[urlKey] = entry
            changed = true
        }
        for (prefix, var bucket) in data.prefixURLStats {
            if var entry = bucket[urlKey], entry.title != cleanTitle {
                entry.title = cleanTitle
                bucket[urlKey] = entry
                data.prefixURLStats[prefix] = bucket
                changed = true
            }
        }
        if changed {
            scheduleSave()
        }
    }

    func recordSearchSelection(query: String, searchQuery: String, isPrivate: Bool, weight: Double = 1.0, now: Date = Date()) {
        guard !isPrivate else { return }
        let cleanQuery = Self.normalizeQuery(query)
        let trimmedOriginal = searchQuery.trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanSearch = Self.normalizeQuery(trimmedOriginal)
        guard !cleanSearch.isEmpty, cleanSearch.count <= 120 else { return }
        let effectiveQuery = cleanQuery.isEmpty ? cleanSearch : cleanQuery

        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        // 1. Global search history entry (preserves clean original display text)
        bumpEntry(in: &data.searchStats, key: cleanSearch, weight: weight, displayURL: trimmedOriginal, title: trimmedOriginal, now: nowTs)

        // 2. Index prefixes of the typed query and search query so future prefixes immediately surface this search
        let queryTrunc = String(effectiveQuery.prefix(24))
        var indexedPrefixes = Set<String>()
        if !queryTrunc.isEmpty {
            for len in 1...queryTrunc.count {
                let prefix = String(queryTrunc.prefix(len))
                indexedPrefixes.insert(prefix)
                let isExact = (len == queryTrunc.count)
                let w = weight * (isExact ? 1.0 : (len >= 2 ? 0.55 : 0.35))
                var bucket = data.prefixSearchStats[prefix] ?? [:]
                bumpEntry(in: &bucket, key: cleanSearch, weight: w, displayURL: trimmedOriginal, title: trimmedOriginal, now: nowTs)
                Self.trimBucket(&bucket, maxCount: 6, now: nowTs)
                data.prefixSearchStats[prefix] = bucket
            }
            bumpIntent(prefix: queryTrunc, isURL: false, weight: weight, now: nowTs)
        }

        // Also index prefixes (len 2..16) of the final chosen search query if different from typed query
        let searchTrunc = String(cleanSearch.prefix(16))
        if searchTrunc.count >= 2 && searchTrunc != queryTrunc {
            for len in 2...searchTrunc.count {
                let prefix = String(searchTrunc.prefix(len))
                if indexedPrefixes.contains(prefix) { continue }
                var bucket = data.prefixSearchStats[prefix] ?? [:]
                bumpEntry(in: &bucket, key: cleanSearch, weight: weight * 0.50, displayURL: trimmedOriginal, title: trimmedOriginal, now: nowTs)
                Self.trimBucket(&bucket, maxCount: 6, now: nowTs)
                data.prefixSearchStats[prefix] = bucket
            }
        }

        // Slightly soften competing URL scores for the exact typed prefix when user explicitly chose a search
        if !queryTrunc.isEmpty, var urlBucket = data.prefixURLStats[queryTrunc] {
            for (k, var entry) in urlBucket {
                entry.score = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs) * 0.85
                entry.lastSelected = nowTs
                urlBucket[k] = entry
            }
            data.prefixURLStats[queryTrunc] = urlBucket
        }

        pruneIfNeeded(now: nowTs)
        scheduleSave()
    }

    func removeURLs(_ rawURLs: Set<String>) {
        guard !rawURLs.isEmpty else { return }
        let keys = Set(rawURLs.compactMap { URL(string: $0).map(Self.normalizeURLKey) })
        guard !keys.isEmpty else { return }

        lock.lock()
        defer { lock.unlock() }

        var changed = false
        for k in keys {
            if data.urlStats.removeValue(forKey: k) != nil { changed = true }
        }
        for (prefix, var bucket) in data.prefixURLStats {
            let before = bucket.count
            for k in keys { bucket.removeValue(forKey: k) }
            if bucket.count != before {
                changed = true
                if bucket.isEmpty {
                    data.prefixURLStats.removeValue(forKey: prefix)
                } else {
                    data.prefixURLStats[prefix] = bucket
                }
            }
        }
        if changed {
            scheduleSave()
        }
    }

    func removeEntries(since cutoff: Date) {
        let cutoffTs = cutoff.timeIntervalSince1970
        lock.lock()
        defer { lock.unlock() }

        data.urlStats = data.urlStats.filter { $0.value.lastSelected < cutoffTs }
        data.domainStats = data.domainStats.filter { $0.value.lastSelected < cutoffTs }
        data.searchStats = data.searchStats.filter { $0.value.lastSelected < cutoffTs }
        data.prefixIntentStats = data.prefixIntentStats.filter { $0.value.lastUpdated < cutoffTs }

        for (prefix, bucket) in data.prefixURLStats {
            let kept = bucket.filter { $0.value.lastSelected < cutoffTs }
            if kept.isEmpty {
                data.prefixURLStats.removeValue(forKey: prefix)
            } else {
                data.prefixURLStats[prefix] = kept
            }
        }
        for (prefix, bucket) in data.prefixSearchStats {
            let kept = bucket.filter { $0.value.lastSelected < cutoffTs }
            if kept.isEmpty {
                data.prefixSearchStats.removeValue(forKey: prefix)
            } else {
                data.prefixSearchStats[prefix] = kept
            }
        }
        scheduleSave()
    }

    func clearAll() {
        lock.lock()
        data = StoreData()
        pendingSaveWorkItem?.cancel()
        pendingSaveWorkItem = nil
        lock.unlock()
        saveQueue.async { [fileURL] in
            try? FileManager.default.removeItem(at: fileURL)
        }
    }

    // MARK: - Scoring & Retrieval

    struct LearnedQuerySnapshot {
        fileprivate let prefersSearch: Bool
        fileprivate let exactBucket: [String: UsageEntry]?
        fileprivate let extendedBestByURLKey: [String: Double]
        fileprivate let urlStats: [String: UsageEntry]
        fileprivate let domainStats: [String: UsageEntry]
        fileprivate let nowTs: TimeInterval

        /// O(1) per-candidate lookup with zero locking, zero URL parsing, and zero prefix scanning.
        func boost(canonicalURLKey urlKey: String, domainLower domKey: String) -> LearnedBoost {
            var boost: Double = 0.0
            var strongPrefix = false
            var strongDomain = false

            if let exactBucket, let entry = exactBucket[urlKey] {
                let decayed = SuggestionUsageStore.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                if decayed > 0.05 {
                    let prefixBoost = min(1_650.0, 450.0 + log2(decayed + 1.0) * 540.0)
                    boost += prefixBoost
                    if decayed >= 0.70 {
                        strongPrefix = true
                    }
                }
            } else if let bestExtended = extendedBestByURLKey[urlKey], bestExtended > 0.15 {
                boost += min(700.0, 190.0 + log2(bestExtended + 1.0) * 250.0)
                if bestExtended >= 1.35 {
                    strongPrefix = true
                }
            }

            if let entry = urlStats[urlKey] {
                let decayed = SuggestionUsageStore.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                if decayed > 0.05 {
                    boost += min(560.0, 110.0 + log2(decayed + 1.0) * 175.0)
                }
            }

            if !domKey.isEmpty, let entry = domainStats[domKey] {
                let decayed = SuggestionUsageStore.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                if decayed > 0.05 {
                    boost += min(320.0, log2(decayed + 1.0) * 105.0)
                    if decayed >= 2.0 {
                        strongDomain = true
                    }
                }
            }

            if prefersSearch && !strongPrefix {
                boost *= 0.65
            }

            return LearnedBoost(
                totalScore: boost,
                hasStrongPrefixMatch: strongPrefix,
                isStrongDomainHabit: strongDomain,
                prefersSearchOverURL: prefersSearch
            )
        }
    }

    /// Precomputes all prefix-level matches for `rawQuery` in a single lock acquisition so scoring
    /// thousands of history candidates stays O(N) instead of O(N * M).
    func makeQuerySnapshot(forQuery rawQuery: String, now: Date = Date()) -> LearnedQuerySnapshot {
        let q = Self.normalizeQuery(rawQuery)
        let prefixKey = String(q.prefix(24))
        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        var prefersSearch = false
        var exactBucket: [String: UsageEntry]? = nil
        var extendedBestByURLKey: [String: Double] = [:]

        if !q.isEmpty {
            if let intent = data.prefixIntentStats[prefixKey] {
                let dURL = Self.decayedValue(intent.urlScore, lastSelected: intent.lastUpdated, now: nowTs)
                let dSearch = Self.decayedValue(intent.searchScore, lastSelected: intent.lastUpdated, now: nowTs)
                if dSearch >= 1.35 && dSearch > dURL * 1.55 {
                    prefersSearch = true
                }
            }
            exactBucket = data.prefixURLStats[prefixKey]
            for (storedPrefix, bucket) in data.prefixURLStats {
                guard storedPrefix.count > prefixKey.count, storedPrefix.hasPrefix(prefixKey) else { continue }
                for (urlKey, entry) in bucket {
                    let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                    if decayed > (extendedBestByURLKey[urlKey] ?? 0.0) {
                        extendedBestByURLKey[urlKey] = decayed
                    }
                }
            }
        }

        return LearnedQuerySnapshot(
            prefersSearch: prefersSearch,
            exactBucket: exactBucket,
            extendedBestByURLKey: extendedBestByURLKey,
            urlStats: data.urlStats,
            domainStats: data.domainStats,
            nowTs: nowTs
        )
    }

    func learnedBoost(
        forQuery rawQuery: String,
        url: URL,
        domain: String,
        now: Date = Date()
    ) -> LearnedBoost {
        learnedBoost(
            forQuery: rawQuery,
            urlKey: Self.normalizeURLKey(url),
            domain: domain,
            now: now
        )
    }

    func learnedBoost(
        forQuery rawQuery: String,
        urlKey rawURLKey: String,
        domain: String,
        now: Date = Date()
    ) -> LearnedBoost {
        let q = Self.normalizeQuery(rawQuery)
        let urlKey = Self.canonicalizeKeyString(rawURLKey)
        let domKey = domain.lowercased()
        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        var boost: Double = 0.0
        var strongPrefix = false
        var strongDomain = false
        var prefersSearch = false

        if !q.isEmpty {
            let prefixKey = String(q.prefix(24))

            // Evaluate learned search-vs-URL intent for this exact prefix
            if let intent = data.prefixIntentStats[prefixKey] {
                let dURL = Self.decayedValue(intent.urlScore, lastSelected: intent.lastUpdated, now: nowTs)
                let dSearch = Self.decayedValue(intent.searchScore, lastSelected: intent.lastUpdated, now: nowTs)
                if dSearch >= 1.35 && dSearch > dURL * 1.55 {
                    prefersSearch = true
                }
            }

            // 1. Exact prefix match: strongest signal of what the user chooses when typing this string
            if let bucket = data.prefixURLStats[prefixKey], let entry = bucket[urlKey] {
                let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                if decayed > 0.05 {
                    let prefixBoost = min(1_650.0, 450.0 + log2(decayed + 1.0) * 540.0)
                    boost += prefixBoost
                    if decayed >= 0.70 {
                        strongPrefix = true
                    }
                }
            } else {
                // 2. Check if user previously typed a longer query starting with `prefixKey` and picked this URL
                var bestExtended: Double = 0.0
                for (storedPrefix, bucket) in data.prefixURLStats {
                    if storedPrefix.count > prefixKey.count,
                       storedPrefix.hasPrefix(prefixKey),
                       let entry = bucket[urlKey] {
                        let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                        if decayed > bestExtended {
                            bestExtended = decayed
                        }
                    }
                }
                if bestExtended > 0.15 {
                    boost += min(700.0, 190.0 + log2(bestExtended + 1.0) * 250.0)
                    if bestExtended >= 1.35 {
                        strongPrefix = true
                    }
                }
            }
        }

        // 3. Global URL affinity
        if let entry = data.urlStats[urlKey] {
            let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
            if decayed > 0.05 {
                boost += min(560.0, 110.0 + log2(decayed + 1.0) * 175.0)
            }
        }

        // 4. Global domain affinity
        if !domKey.isEmpty, let entry = data.domainStats[domKey] {
            let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
            if decayed > 0.05 {
                boost += min(320.0, log2(decayed + 1.0) * 105.0)
                if decayed >= 2.0 {
                    strongDomain = true
                }
            }
        }

        if prefersSearch && !strongPrefix {
            boost *= 0.65
        }

        return LearnedBoost(
            totalScore: boost,
            hasStrongPrefixMatch: strongPrefix,
            isStrongDomainHabit: strongDomain,
            prefersSearchOverURL: prefersSearch
        )
    }

    func prefersSearchIntent(forQuery rawQuery: String, now: Date = Date()) -> Bool {
        let q = Self.normalizeQuery(rawQuery)
        guard !q.isEmpty else { return false }
        let prefixKey = String(q.prefix(24))
        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        guard let intent = data.prefixIntentStats[prefixKey] else { return false }
        let dURL = Self.decayedValue(intent.urlScore, lastSelected: intent.lastUpdated, now: nowTs)
        let dSearch = Self.decayedValue(intent.searchScore, lastSelected: intent.lastUpdated, now: nowTs)
        return dSearch >= 1.35 && dSearch > dURL * 1.55
    }

    /// Returns previously chosen URLs for this prefix (plus matching high-affinity global URLs)
    /// so learned destinations continue to surface even after aging out of recent history.
    func learnedURLCandidates(forQuery rawQuery: String, now: Date = Date()) -> [LearnedURLCandidate] {
        let q = Self.normalizeQuery(rawQuery)
        guard !q.isEmpty else { return [] }
        let prefixKey = String(q.prefix(24))
        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        var bestByKey: [String: (score: Double, entry: UsageEntry)] = [:]

        if let bucket = data.prefixURLStats[prefixKey] {
            for (urlKey, entry) in bucket {
                let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                guard decayed >= 0.18 else { continue }
                bestByKey[urlKey] = (decayed * 2.0, entry)
            }
        }

        // Extended prefix matches (user typed a longer prefix before, e.g. "ghub" -> github.com)
        for (storedPrefix, bucket) in data.prefixURLStats where storedPrefix.count > prefixKey.count && storedPrefix.hasPrefix(prefixKey) {
            for (urlKey, entry) in bucket {
                let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                guard decayed >= 0.35 else { continue }
                let weighted = decayed * 1.15
                if let prev = bestByKey[urlKey], prev.score >= weighted { continue }
                bestByKey[urlKey] = (weighted, entry)
            }
        }

        // High-affinity global URLs matching query by host/path/title
        if q.count >= 2 {
            for (urlKey, entry) in data.urlStats {
                let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
                guard decayed >= 0.85 else { continue }
                if urlKey.contains(q) || entry.title.lowercased().contains(q) {
                    let weighted = decayed * 0.75
                    if let prev = bestByKey[urlKey], prev.score >= weighted { continue }
                    bestByKey[urlKey] = (weighted, entry)
                }
            }
        }

        let sorted = bestByKey.sorted { $0.value.score > $1.value.score }
        var out: [LearnedURLCandidate] = []
        for (urlKey, pair) in sorted.prefix(8) {
            guard let url = URL(string: pair.entry.displayURL) else { continue }
            out.append(LearnedURLCandidate(
                url: url,
                urlKey: urlKey,
                title: pair.entry.title,
                count: pair.entry.count,
                lastSelected: Date(timeIntervalSince1970: pair.entry.lastSelected)
            ))
        }
        return out
    }

    /// Returns previously chosen search queries matching the typed query (prefix, word-prefix, or multi-token),
    /// ordered by decayed habit strength and match quality.
    func learnedSearchSuggestions(forQuery rawQuery: String, now: Date = Date()) -> [String] {
        let q = Self.normalizeQuery(rawQuery)
        guard !q.isEmpty else { return [] }
        let tokens = q.split(whereSeparator: { $0.isWhitespace }).map(String.init)
        let prefixKey = String(q.prefix(24))
        let nowTs = now.timeIntervalSince1970

        lock.lock()
        defer { lock.unlock() }

        var bestByQuery: [String: (score: Double, display: String)] = [:]

        func consider(searchKey: String, display: String, score: Double) {
            guard searchKey != q, score >= 0.30 else { return }
            let trimmedDisplay = display.trimmingCharacters(in: .whitespacesAndNewlines)
            guard !trimmedDisplay.isEmpty else { return }
            if let existing = bestByQuery[searchKey], existing.score >= score { return }
            bestByQuery[searchKey] = (score, trimmedDisplay)
        }

        // 1. Direct & extended prefix search buckets
        for (storedPrefix, bucket) in data.prefixSearchStats where storedPrefix == prefixKey || storedPrefix.hasPrefix(prefixKey) {
            let weight: Double = (storedPrefix == prefixKey) ? 1.35 : 0.80
            for (searchQ, entry) in bucket {
                guard searchQ != q else { continue }
                let matches = searchQ.hasPrefix(q) || (tokens.count > 1 && tokens.allSatisfy { searchQ.contains($0) })
                guard matches else { continue }
                let val = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs) * weight
                consider(searchKey: searchQ, display: entry.displayURL.isEmpty ? searchQ : entry.displayURL, score: val)
            }
        }

        // 2. Global search history (supports word-boundary prefix & multi-token recall)
        for (searchQ, entry) in data.searchStats where searchQ != q {
            let decayed = Self.decayedValue(entry.score, lastSelected: entry.lastSelected, now: nowTs)
            guard decayed >= 0.30 else { continue }
            let multiplier: Double
            if searchQ.hasPrefix(q) {
                multiplier = 1.25
            } else if tokens.count == 1 && q.count >= 2 {
                let words = searchQ.split(whereSeparator: { !$0.isLetter && !$0.isNumber })
                if words.contains(where: { $0.hasPrefix(q) }) {
                    multiplier = 0.85
                } else {
                    continue
                }
            } else if tokens.count > 1 && tokens.allSatisfy({ searchQ.contains($0) }) {
                multiplier = 0.95
            } else {
                continue
            }
            consider(searchKey: searchQ, display: entry.displayURL.isEmpty ? searchQ : entry.displayURL, score: decayed * multiplier)
        }

        return bestByQuery.values
            .sorted { $0.score > $1.score }
            .prefix(4)
            .map(\.display)
    }

    // MARK: - Helpers

    private static func normalizedHost(for url: URL) -> String {
        guard let host = url.host?.lowercased(), !host.isEmpty else { return "" }
        return (host.hasPrefix("www.") && host.count > 4) ? String(host.dropFirst(4)) : host
    }

    private static func sanitizedTitle(_ title: String, domain: String) -> String {
        let trimmed = title.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty || trimmed.lowercased() == "about:blank" { return "" }
        // Don't overwrite a richer title with a bare domain string
        if !domain.isEmpty && trimmed.lowercased() == domain.lowercased() { return "" }
        return trimmed
    }

    private static func canonicalizeKeyString(_ rawKey: String) -> String {
        var key = rawKey.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
        if key.hasPrefix("www.") && key.count > 4 {
            key = String(key.dropFirst(4))
        }
        // Strip trailing slash on bare-host or path keys (preserving query string if present)
        if !key.contains("?") {
            while key.count > 1 && key.hasSuffix("/") {
                key.removeLast()
            }
        } else if let qIdx = key.firstIndex(of: "?") {
            var base = String(key[..<qIdx])
            let queryPart = String(key[qIdx...])
            while base.count > 1 && base.hasSuffix("/") {
                base.removeLast()
            }
            key = base + queryPart
        }
        return key
    }

    private static func normalizeQuery(_ raw: String) -> String {
        raw.trimmingCharacters(in: .whitespacesAndNewlines).lowercased()
    }

    private static func decayedValue(_ score: Double, lastSelected: TimeInterval, now: TimeInterval) -> Double {
        let age = max(0, now - lastSelected)
        return score * pow(0.5, age / halfLifeSeconds)
    }

    private func bumpIntent(prefix: String, isURL: Bool, weight: Double, now: TimeInterval) {
        if var existing = data.prefixIntentStats[prefix] {
            existing.urlScore = Self.decayedValue(existing.urlScore, lastSelected: existing.lastUpdated, now: now)
            existing.searchScore = Self.decayedValue(existing.searchScore, lastSelected: existing.lastUpdated, now: now)
            if isURL {
                existing.urlScore += weight
            } else {
                existing.searchScore += weight
            }
            existing.lastUpdated = now
            data.prefixIntentStats[prefix] = existing
        } else {
            data.prefixIntentStats[prefix] = IntentBalance(
                urlScore: isURL ? weight : 0,
                searchScore: isURL ? 0 : weight,
                lastUpdated: now
            )
        }
    }

    private func bumpEntry(
        in dict: inout [String: UsageEntry],
        key: String,
        weight: Double,
        displayURL: String,
        title: String,
        now: TimeInterval
    ) {
        if var existing = dict[key] {
            let decayed = Self.decayedValue(existing.score, lastSelected: existing.lastSelected, now: now)
            existing.score = decayed + weight
            existing.count += 1
            existing.lastSelected = max(existing.lastSelected, now)
            if !displayURL.isEmpty { existing.displayURL = displayURL }
            if !title.isEmpty { existing.title = title }
            dict[key] = existing
        } else {
            dict[key] = UsageEntry(
                score: weight,
                count: 1,
                lastSelected: now,
                displayURL: displayURL,
                title: title
            )
        }
    }

    private static func trimBucket(_ bucket: inout [String: UsageEntry], maxCount: Int, now: TimeInterval) {
        guard bucket.count > maxCount else { return }
        let sorted = bucket.sorted {
            decayedValue($0.value.score, lastSelected: $0.value.lastSelected, now: now)
                > decayedValue($1.value.score, lastSelected: $1.value.lastSelected, now: now)
        }
        var next: [String: UsageEntry] = [:]
        for (k, v) in sorted.prefix(maxCount) {
            next[k] = v
        }
        bucket = next
    }

    private func pruneIfNeeded(now: TimeInterval) {
        if data.urlStats.count > Self.maxGlobalURLs {
            Self.trimBucket(&data.urlStats, maxCount: Self.maxGlobalURLs, now: now)
        }
        if data.domainStats.count > Self.maxGlobalDomains {
            Self.trimBucket(&data.domainStats, maxCount: Self.maxGlobalDomains, now: now)
        }
        if data.searchStats.count > Self.maxGlobalSearches {
            Self.trimBucket(&data.searchStats, maxCount: Self.maxGlobalSearches, now: now)
        }
        if data.prefixURLStats.count > Self.maxPrefixBuckets {
            let ranked = data.prefixURLStats.map { (prefix, bucket) -> (String, Double) in
                let best = bucket.values.map { Self.decayedValue($0.score, lastSelected: $0.lastSelected, now: now) }.max() ?? 0
                return (prefix, best)
            }.sorted { $0.1 > $1.1 }
            let keep = Set(ranked.prefix(Self.maxPrefixBuckets).map(\.0))
            data.prefixURLStats = data.prefixURLStats.filter { keep.contains($0.key) }
        }
        if data.prefixSearchStats.count > Self.maxSearchPrefixBuckets {
            let ranked = data.prefixSearchStats.map { (prefix, bucket) -> (String, Double) in
                let best = bucket.values.map { Self.decayedValue($0.score, lastSelected: $0.lastSelected, now: now) }.max() ?? 0
                return (prefix, best)
            }.sorted { $0.1 > $1.1 }
            let keep = Set(ranked.prefix(Self.maxSearchPrefixBuckets).map(\.0))
            data.prefixSearchStats = data.prefixSearchStats.filter { keep.contains($0.key) }
        }
        if data.prefixIntentStats.count > Self.maxIntentBuckets {
            let ranked = data.prefixIntentStats.map { (prefix, bal) -> (String, Double) in
                let total = Self.decayedValue(bal.urlScore + bal.searchScore, lastSelected: bal.lastUpdated, now: now)
                return (prefix, total)
            }.sorted { $0.1 > $1.1 }
            let keep = Set(ranked.prefix(Self.maxIntentBuckets).map(\.0))
            data.prefixIntentStats = data.prefixIntentStats.filter { keep.contains($0.key) }
        }
    }

    private func loadFromDisk() {
        guard let raw = try? Data(contentsOf: fileURL),
              var decoded = try? JSONDecoder().decode(StoreData.self, from: raw) else {
            return
        }
        migrateIfNeeded(&decoded)
        lock.lock()
        data = decoded
        lock.unlock()
    }

    private func migrateIfNeeded(_ store: inout StoreData) {
        guard store.version < 2 else { return }

        func mergeEntry(_ existing: UsageEntry?, with incoming: UsageEntry) -> UsageEntry {
            guard var cur = existing else { return incoming }
            cur.score += incoming.score
            cur.count += incoming.count
            if incoming.lastSelected > cur.lastSelected {
                cur.lastSelected = incoming.lastSelected
                if !incoming.displayURL.isEmpty { cur.displayURL = incoming.displayURL }
                if !incoming.title.isEmpty { cur.title = incoming.title }
            } else if cur.title.isEmpty && !incoming.title.isEmpty {
                cur.title = incoming.title
            }
            return cur
        }

        // Canonicalize urlStats and filter out legacy search-result URLs
        var newURLStats: [String: UsageEntry] = [:]
        for (oldKey, entry) in store.urlStats {
            if let u = URL(string: entry.displayURL) {
                if let sq = Self.extractedSearchQuery(from: u) {
                    let sKey = Self.normalizeQuery(sq)
                    store.searchStats[sKey] = mergeEntry(store.searchStats[sKey], with: UsageEntry(
                        score: entry.score,
                        count: entry.count,
                        lastSelected: entry.lastSelected,
                        displayURL: sq,
                        title: sq
                    ))
                    continue
                }
                if Self.isLowQualitySuggestionURL(u) { continue }
                let canonical = Self.canonicalURL(u)
                let newKey = Self.normalizeURLKey(canonical)
                var cleaned = entry
                cleaned.displayURL = canonical.absoluteString
                newURLStats[newKey] = mergeEntry(newURLStats[newKey], with: cleaned)
            } else {
                let newKey = Self.canonicalizeKeyString(oldKey)
                newURLStats[newKey] = mergeEntry(newURLStats[newKey], with: entry)
            }
        }
        store.urlStats = newURLStats

        // Canonicalize prefixURLStats
        var newPrefixURLs: [String: [String: UsageEntry]] = [:]
        for (prefix, bucket) in store.prefixURLStats {
            var nextBucket: [String: UsageEntry] = [:]
            for (oldKey, entry) in bucket {
                if let u = URL(string: entry.displayURL) {
                    if Self.isLowQualitySuggestionURL(u) { continue }
                    let canonical = Self.canonicalURL(u)
                    let newKey = Self.normalizeURLKey(canonical)
                    var cleaned = entry
                    cleaned.displayURL = canonical.absoluteString
                    nextBucket[newKey] = mergeEntry(nextBucket[newKey], with: cleaned)
                } else {
                    let newKey = Self.canonicalizeKeyString(oldKey)
                    nextBucket[newKey] = mergeEntry(nextBucket[newKey], with: entry)
                }
            }
            if !nextBucket.isEmpty {
                newPrefixURLs[prefix] = nextBucket
            }
        }
        store.prefixURLStats = newPrefixURLs

        // Backfill searchStats from legacy prefixSearchStats
        for (_, bucket) in store.prefixSearchStats {
            for (searchKey, entry) in bucket {
                store.searchStats[searchKey] = mergeEntry(store.searchStats[searchKey], with: entry)
            }
        }

        store.version = 2
    }

    private func scheduleSave() {
        pendingSaveWorkItem?.cancel()
        let work = DispatchWorkItem { [weak self] in
            guard let self else { return }
            self.lock.lock()
            let snapshot = self.data
            self.lock.unlock()
            if let encoded = try? JSONEncoder().encode(snapshot) {
                try? encoded.write(to: self.fileURL, options: .atomic)
            }
        }
        pendingSaveWorkItem = work
        saveQueue.asyncAfter(deadline: .now() + 0.45, execute: work)
    }
}
