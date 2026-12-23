import Foundation

enum URLInputNormalizer {
    static func normalize(_ rawInput: String, search: (String) -> URL) -> URL {
        let trimmed = rawInput.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty {
            return URL(string: "safarium://start")!
        }
        // URL schemes are case-insensitive ("HTTP://", "Safarium://", "ABOUT:blank"); any explicit "scheme://" is also kept as typed.
        let lowered = trimmed.lowercased()
        let knownPrefixes = ["mailto:", "tel:", "sms:", "facetime:", "safarium://", "http://", "https://", "about:", "chrome://", "chrome-extension://", "file://", "view-source:"]
        let hasExplicitScheme = trimmed.range(of: #"^[A-Za-z][A-Za-z0-9+.\-]*://"#, options: .regularExpression) != nil
        if knownPrefixes.contains(where: { lowered.hasPrefix($0) }) || hasExplicitScheme {
            if let url = URL(string: trimmed) {
                return url
            }
        }
        // Local development hosts (localhost, IP literals, *.local) have no TLS: default to http, like Safari/Chrome.
        if !trimmed.contains(" "), isLocalHostInput(trimmed), let url = URL(string: "http://\(trimmed)") {
            return url
        }
        // Check if it looks like a domain (contains a dot and no spaces)
        if !trimmed.contains(" ") && trimmed.contains(".") {
            if let url = URL(string: "https://\(trimmed)") {
                return url
            }
        }
        return search(trimmed)
    }

    /// True when the typed text's host part is `localhost`, `*.localhost`, `*.local`, an IPv4 literal or a bracketed IPv6 literal.
    static func isLocalHostInput(_ input: String) -> Bool {
        var authority = Substring(input)
        if let end = authority.firstIndex(where: { $0 == "/" || $0 == "?" || $0 == "#" }) {
            authority = authority[..<end]
        }
        if authority.hasPrefix("[") { return authority.contains("]") }
        var host = authority
        if let colon = authority.lastIndex(of: ":") {
            let port = authority[authority.index(after: colon)...]
            guard !port.isEmpty, port.allSatisfy({ $0.isASCII && $0.isNumber }) else { return false }
            host = authority[..<colon]
        }
        let h = host.lowercased()
        if h == "localhost" || h.hasSuffix(".localhost") || h.hasSuffix(".local") { return true }
        let parts = h.split(separator: ".", omittingEmptySubsequences: false)
        return parts.count == 4 && parts.allSatisfy { !$0.isEmpty && $0.count <= 3 && $0.allSatisfy { $0.isASCII && $0.isNumber } && Int($0)! <= 255 }
    }

}
