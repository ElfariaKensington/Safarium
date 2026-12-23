import Foundation

@main
struct URLBridgeTests {
    static func main() {
        func normalize(_ input: String) -> (Int32, String) {
            var buffer = [CChar](repeating: 0, count: 4096)
            let count = input.withCString { source in
                safariumNormalizeURL(source, &buffer, Int32(buffer.count))
            }
            return (count, String(cString: buffer))
        }
        for (input, expected) in [
            ("", "safarium://start"),
            (" example.com ", "https://example.com"),
            ("localhost:8080", "http://localhost:8080"),
            ("127.0.0.1/path", "http://127.0.0.1/path"),
            ("https://example.com/a?q=1", "https://example.com/a?q=1"),
            ("about:blank", "about:blank")
        ] {
            precondition(normalize(input).1 == expected, input)
        }
        precondition(normalize("hello world").1 == BrowserSearchEngine.google.searchURL(for: "hello world").absoluteString)
        precondition(BrowserSearchEngine.duckDuckGo.searchURL(for: "c++").absoluteString.contains("%2B%2B"))
        precondition(safariumNormalizeURL(nil, nil, 0) == 0)
        var widths = [Double](repeating: 0, count: 3)
        precondition(safariumCompactTabMetrics(600, 3, 1, 1, &widths) == 1)
        precondition(widths == [36, 279, 280])
        precondition(safariumCompactTabMetrics(600, 0, 0, 0, &widths) == 0)
        precondition(safariumCompactTrackWidth(1200, 900, 2, 0, 0, 0) == 581)
        precondition(safariumCompactTrackWidth(1200, 200, 2, 0, 1, 0) == 200)
        precondition(safariumCompactTrackWidth(1200, 900, 2, 0, 0, 1) == 428)
        print("Swift bridge tests passed")
    }
}
