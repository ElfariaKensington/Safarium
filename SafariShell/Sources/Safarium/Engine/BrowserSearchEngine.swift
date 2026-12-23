import Foundation

enum BrowserSearchEngine: Int, CaseIterable {
    case google = 0
    case duckDuckGo = 1
    case bing = 2
    case yahoo = 3
    case ecosia = 4
    case perplexity = 5
    case kagi = 6

    var displayName: String {
        switch self {
        case .google: return "Google"
        case .duckDuckGo: return "DuckDuckGo"
        case .bing: return "Bing"
        case .yahoo: return "Yahoo"
        case .ecosia: return "Ecosia"
        case .perplexity: return "Perplexity"
        case .kagi: return "Kagi"
        }
    }

    func searchURL(for query: String) -> URL {
        var comps = URLComponents()
        comps.scheme = "https"
        switch self {
        case .google:
            comps.host = "www.google.com"
            comps.path = "/search"
            comps.queryItems = [URLQueryItem(name: "q", value: query)]
        case .duckDuckGo:
            comps.host = "duckduckgo.com"
            comps.path = "/"
            comps.queryItems = [URLQueryItem(name: "q", value: query)]
        case .bing:
            comps.host = "www.bing.com"
            comps.path = "/search"
            comps.queryItems = [URLQueryItem(name: "q", value: query)]
        case .yahoo:
            comps.host = "search.yahoo.com"
            comps.path = "/search"
            comps.queryItems = [URLQueryItem(name: "p", value: query)]
        case .ecosia:
            comps.host = "www.ecosia.org"
            comps.path = "/search"
            comps.queryItems = [URLQueryItem(name: "q", value: query)]
        case .perplexity:
            comps.host = "www.perplexity.ai"
            comps.path = "/search"
            comps.queryItems = [URLQueryItem(name: "q", value: query)]
        case .kagi:
            comps.host = "kagi.com"
            comps.path = "/search"
            comps.queryItems = [URLQueryItem(name: "q", value: query)]
        }
        // URLQueryItem leaves "+" raw, which servers decode as a space ("c++" -> "c  "): encode it explicitly.
        if let q = comps.percentEncodedQuery { comps.percentEncodedQuery = q.replacingOccurrences(of: "+", with: "%2B") }
        return comps.url ?? URL(string: "about:blank")!
    }

    func suggestURL(for query: String) -> URL? {
        var comps = URLComponents()
        comps.scheme = "https"
        switch self {
        case .google, .perplexity, .kagi:
            comps.host = "suggestqueries.google.com"
            comps.path = "/complete/search"
            comps.queryItems = [
                URLQueryItem(name: "client", value: "firefox"),
                URLQueryItem(name: "q", value: query)
            ]
        case .duckDuckGo:
            comps.host = "duckduckgo.com"
            comps.path = "/ac/"
            comps.queryItems = [
                URLQueryItem(name: "q", value: query),
                URLQueryItem(name: "type", value: "list")
            ]
        case .bing:
            comps.host = "api.bing.com"
            comps.path = "/osjson.aspx"
            comps.queryItems = [URLQueryItem(name: "query", value: query)]
        case .yahoo:
            comps.host = "search.yahoo.com"
            comps.path = "/sugg/ff"
            comps.queryItems = [
                URLQueryItem(name: "output", value: "fxjson"),
                URLQueryItem(name: "command", value: query)
            ]
        case .ecosia:
            comps.host = "ac.ecosia.org"
            comps.path = "/autocomplete"
            comps.queryItems = [
                URLQueryItem(name: "q", value: query),
                URLQueryItem(name: "type", value: "list")
            ]
        }
        return comps.url
    }
}
