import Foundation
import Security

struct CLIModelOption: Equatable, Sendable {
    let id: String
    let title: String
    /// Thinking (reasoning effort) levels the model accepts, lowest first. Empty: the CLI has no such setting for it.
    var thinkingLevels: [String] = []
    /// Level the CLI uses when none is chosen; nil when unknown.
    var defaultThinking: String? = nil

    static let thinkingOrder = ["none", "minimal", "low", "medium", "high", "xhigh", "max", "ultra"]

    static func thinkingTitle(_ level: String) -> String {
        switch level {
        case "xhigh": return "XHigh"
        default: return level.prefix(1).uppercased() + level.dropFirst()
        }
    }
}

enum AIProviderFeature: String {
    case describedExtension = "DescribedExtension"
    case notifyMe = "NotifyMe"
}

enum DescribedExtensionProvider: String, CaseIterable, Identifiable, Codable {
    case antigravity, claudeCode, codex
    case openAI, claude, gemini, compatible, local

    var id: String { rawValue }

    var isCLI: Bool {
        switch self {
        case .antigravity, .claudeCode, .codex: return true
        default: return false
        }
    }

    var cliBinaryName: String? {
        switch self {
        case .antigravity: return "agy"
        case .claudeCode: return "claude"
        case .codex: return "codex"
        default: return nil
        }
    }

    var title: String {
        switch self {
        case .antigravity: return "Antigravity"
        case .claudeCode: return "Claude Code"
        case .codex: return "Codex"
        case .openAI: return "ChatGPT (OpenAI API)"
        case .claude: return "Claude (API)"
        case .gemini: return "Gemini (API)"
        case .compatible: return "OpenAI-compatible API"
        case .local: return "Local model"
        }
    }

    var defaultEndpoint: String {
        switch self {
        case .antigravity, .claudeCode, .codex: return ""
        case .openAI: return "https://api.openai.com/v1/chat/completions"
        case .claude: return "https://api.anthropic.com/v1/messages"
        case .gemini: return "https://generativelanguage.googleapis.com/v1beta/openai/chat/completions"
        case .compatible: return ""
        case .local: return "http://127.0.0.1:11434/v1/chat/completions"
        }
    }

    var editableEndpoint: Bool { self == .compatible || self == .local }
    var requiresKey: Bool { !isCLI && !editableEndpoint }

    private static let defaults = UserDefaults.standard
    static var selected: Self { selected(for: .describedExtension) }

    static func selection(for feature: AIProviderFeature) -> Self? {
        defaults.string(forKey: "\(feature.rawValue).Provider").flatMap(Self.init(rawValue:))
    }

    static func useSharedSettings() {
        defaults.removeObject(forKey: "\(AIProviderFeature.notifyMe.rawValue).Provider")
    }

    static func selected(for feature: AIProviderFeature) -> Self {
        if let saved = selection(for: feature) {
            return saved
        }
        if feature == .notifyMe { return selected }
        if let installedCLI = allCases.first(where: { $0.isCLI && $0.isCLIInstalled }) {
            return installedCLI
        }
        return .openAI
    }

    static var cliSearchDirectories: [String] {
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        var dirs: [String] = [
            "\(home)/.local/bin",
            "/opt/homebrew/bin",
            "/usr/local/bin",
            "\(home)/.npm-global/bin",
            "\(home)/.bun/bin",
            "\(home)/.volta/bin",
            "\(home)/.cargo/bin",
            "/opt/homebrew/opt/node/bin",
            "/Applications/Antigravity.app/Contents/Resources/app/bin",
        ]
        // Support nvm-managed Node CLIs (e.g., codex installed via npm under nvm).
        let nvmRoot = "\(home)/.nvm/versions/node"
        if let versions = try? FileManager.default.contentsOfDirectory(atPath: nvmRoot) {
            for version in versions.sorted(by: >) {
                dirs.append("\(nvmRoot)/\(version)/bin")
            }
        }
        if let envPath = ProcessInfo.processInfo.environment["PATH"] {
            for entry in envPath.split(separator: ":").map(String.init) where !entry.isEmpty {
                dirs.append(entry)
            }
        }
        dirs.append(contentsOf: ["/usr/bin", "/bin", "/usr/sbin", "/sbin"])
        var seen = Set<String>()
        return dirs.filter { seen.insert($0).inserted }
    }

    var resolvedCLIPath: String? {
        guard let binary = cliBinaryName else { return nil }
        let fm = FileManager.default
        for dir in Self.cliSearchDirectories {
            let candidate = (dir as NSString).appendingPathComponent(binary)
            if fm.isExecutableFile(atPath: candidate) {
                return candidate
            }
        }
        return nil
    }

    var isCLIInstalled: Bool {
        resolvedCLIPath != nil
    }

    func model(for feature: AIProviderFeature = .describedExtension) -> String {
        Self.defaults.string(forKey: preference("Model", feature)) ?? ""
    }

    /// Chosen thinking level for Codex / Claude Code ("" = the CLI's default). Antigravity keeps the level in its
    /// model ID (`gemini-4-neon-high`), so it never uses this.
    func thinkingLevel(for feature: AIProviderFeature = .describedExtension) -> String {
        Self.defaults.string(forKey: preference("Thinking", feature)) ?? ""
    }

    func saveThinkingLevel(_ level: String, for feature: AIProviderFeature = .describedExtension) {
        guard isCLI else { return }
        Self.defaults.set(level.trimmingCharacters(in: .whitespacesAndNewlines), forKey: preference("Thinking", feature))
    }

    /// Whether the thinking level travels as its own CLI flag (Codex, Claude Code) rather than in the model ID.
    var usesThinkingFlag: Bool { self == .codex || self == .claudeCode }

    func endpoint(for feature: AIProviderFeature = .describedExtension) -> String {
        editableEndpoint ? Self.defaults.string(forKey: preference("Endpoint", feature)) ?? defaultEndpoint : defaultEndpoint
    }

    private func preference(_ field: String, _ feature: AIProviderFeature) -> String {
        "\(feature.rawValue).\(rawValue).\(field)"
    }

    private func keychainQuery(for feature: AIProviderFeature) -> [String: Any] {
        [kSecClass as String: kSecClassGenericPassword,
         kSecAttrService as String: "Safarium.\(feature.rawValue)",
         kSecAttrAccount as String: rawValue]
    }

    func apiKey(for feature: AIProviderFeature = .describedExtension) throws -> String {
        var query = keychainQuery(for: feature)
        query[kSecReturnData as String] = true
        var result: CFTypeRef?
        let status = SecItemCopyMatching(query as CFDictionary, &result)
        if status == errSecItemNotFound { return "" }
        guard status == errSecSuccess, let data = result as? Data, let key = String(data: data, encoding: .utf8) else {
            throw DescribedExtensionError.message("Safarium could not read the provider’s key from Keychain.")
        }
        return key
    }

    func saveCLIModel(_ modelID: String, for feature: AIProviderFeature = .describedExtension) {
        guard isCLI else { return }
        let clean = modelID.trimmingCharacters(in: .whitespacesAndNewlines)
        Self.defaults.set(clean, forKey: preference("Model", feature))
        if isCLIInstalled {
            Self.defaults.set(rawValue, forKey: "\(feature.rawValue).Provider")
        }
    }

    var cachedOrDefaultCLIModels: [CLIModelOption] {
        if let cached = CLIModelCache.shared.get(for: self), !cached.isEmpty {
            return cached
        }
        return Self.fallbackCLIModels(for: self)
    }

    func fetchCLIModels() async -> [CLIModelOption] {
        if let cached = CLIModelCache.shared.get(for: self), !cached.isEmpty {
            return cached
        }
        let discovered: [CLIModelOption]
        switch self {
        case .antigravity:
            discovered = await fetchAntigravityModels()
        case .codex:
            discovered = Self.loadCodexCachedModels()
        case .claudeCode:
            discovered = Self.fallbackCLIModels(for: .claudeCode)
        default:
            discovered = []
        }
        let result = discovered.isEmpty ? Self.fallbackCLIModels(for: self) : discovered
        CLIModelCache.shared.set(result, for: self)
        return result
    }

    static func fallbackCLIModels(for provider: Self) -> [CLIModelOption] {
        switch provider {
        case .antigravity:
            return groupThinkingVariants([
                CLIModelOption(id: "", title: "Automatic (default)"),
                CLIModelOption(id: "gemini-4-hydrogen-high", title: "Gemini 4 Hydrogen (High)"),
                CLIModelOption(id: "gemini-4-neon-high", title: "Gemini 4 Neon (High)"),
                CLIModelOption(id: "gemini-4-carbon-high", title: "Gemini 4 Carbon (High)"),
                CLIModelOption(id: "claude-sonnet-5-5-high", title: "Claude Sonnet 5.5 (High)"),
                CLIModelOption(id: "claude-opus-5-5-high", title: "Claude Opus 5.5 (High)"),
            ])
        case .claudeCode:
            return [
                CLIModelOption(id: "", title: "Automatic (default)", thinkingLevels: claudeEffortLevels),
                CLIModelOption(id: "sonnet", title: "Claude Sonnet (latest)", thinkingLevels: claudeEffortLevels),
                CLIModelOption(id: "opus", title: "Claude Opus (latest)", thinkingLevels: claudeEffortLevels),
                CLIModelOption(id: "haiku", title: "Claude Haiku (latest)", thinkingLevels: claudeEffortLevels),
                CLIModelOption(id: "fable", title: "Claude Fable (latest)", thinkingLevels: claudeEffortLevels),
            ]
        case .codex:
            let cached = loadCodexCachedModels()
            if !cached.isEmpty { return cached }
            return [
                CLIModelOption(id: "", title: "Automatic (default)"),
            ]
        default:
            return []
        }
    }

    /// `claude --effort` values.
    static let claudeEffortLevels = ["low", "medium", "high", "xhigh", "max"]

    /// Folds Antigravity's per-level model IDs (`gemini-4-neon-low`, `…-high`; titles "Gemini 4 Neon (Low)") into one
    /// option per model whose id is the base and whose `thinkingLevels` lists the levels on offer. Models without
    /// level variants (Automatic, Orchestrator) pass through unchanged.
    static func groupThinkingVariants(_ options: [CLIModelOption]) -> [CLIModelOption] {
        var result: [CLIModelOption] = []
        var indexByBase: [String: Int] = [:]
        for option in options {
            guard let (base, level) = splitThinkingSuffix(option.id) else {
                result.append(option)
                continue
            }
            if let i = indexByBase[base] {
                if !result[i].thinkingLevels.contains(level) { result[i].thinkingLevels.append(level) }
            } else {
                var title = option.title
                if let open = title.range(of: " (", options: .backwards), title.hasSuffix(")") {
                    title = String(title[..<open.lowerBound])
                }
                indexByBase[base] = result.count
                result.append(CLIModelOption(id: base, title: title, thinkingLevels: [level]))
            }
        }
        for i in result.indices where !result[i].thinkingLevels.isEmpty {
            result[i].thinkingLevels.sort {
                (CLIModelOption.thinkingOrder.firstIndex(of: $0) ?? 99) < (CLIModelOption.thinkingOrder.firstIndex(of: $1) ?? 99)
            }
            result[i].defaultThinking = result[i].thinkingLevels.contains("high") ? "high" : result[i].thinkingLevels.last
        }
        return result
    }

    /// `gemini-4-neon-xhigh` → ("gemini-4-neon", "xhigh"); nil when the ID carries no level.
    static func splitThinkingSuffix(_ id: String) -> (base: String, level: String)? {
        guard let dash = id.lastIndex(of: "-") else { return nil }
        let level = String(id[id.index(after: dash)...])
        let base = String(id[..<dash])
        guard !base.isEmpty, CLIModelOption.thinkingOrder.contains(level) else { return nil }
        return (base, level)
    }

    static func parseAntigravityModelsOutput(_ text: String) -> [CLIModelOption] {
        var options = [CLIModelOption(id: "", title: "Automatic (default)")]
        var seen = Set<String>([""])
        for line in text.components(separatedBy: .newlines) {
            let parts = line.split(separator: "\t", maxSplits: 1).map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            guard parts.count == 2, !parts[0].isEmpty, !parts[1].isEmpty, seen.insert(parts[0]).inserted else { continue }
            options.append(CLIModelOption(id: parts[0], title: parts[1]))
        }
        return options.count > 1 ? options : []
    }

    static func loadCodexCachedModels() -> [CLIModelOption] {
        let home = FileManager.default.homeDirectoryForCurrentUser.path
        let configModel = readCodexDefaultModel(at: "\(home)/.codex/config.toml")
        let defaultTitle = configModel.map { "Automatic (\($0))" } ?? "Automatic (default)"
        var options = [CLIModelOption(id: "", title: defaultTitle)]
        var seen = Set<String>([""])

        let cachePath = "\(home)/.codex/models_cache.json"
        if let data = try? Data(contentsOf: URL(fileURLWithPath: cachePath)),
           let root = try? JSONSerialization.jsonObject(with: data) as? [String: Any],
           let models = root["models"] as? [[String: Any]] {
            for entry in models {
                guard (entry["visibility"] as? String) != "hide",
                      let slug = entry["slug"] as? String, !slug.isEmpty,
                      seen.insert(slug).inserted else { continue }
                let display = (entry["display_name"] as? String).flatMap { $0.isEmpty ? nil : $0 } ?? slug
                let levels = (entry["supported_reasoning_levels"] as? [[String: Any]] ?? []).compactMap { $0["effort"] as? String }
                options.append(CLIModelOption(id: slug, title: display, thinkingLevels: levels,
                                              defaultThinking: entry["default_reasoning_level"] as? String))
            }
        }
        if let configModel, !configModel.isEmpty, seen.insert(configModel).inserted {
            options.append(CLIModelOption(id: configModel, title: configModel, thinkingLevels: codexCommonLevels))
        }
        // Automatic runs the config's model: offer its levels, or the ones every listed model accepts.
        if let configModel, let match = options.first(where: { $0.id == configModel }), !match.thinkingLevels.isEmpty {
            options[0].thinkingLevels = match.thinkingLevels
            options[0].defaultThinking = match.defaultThinking
        } else {
            let listed = options.dropFirst().map(\.thinkingLevels).filter { !$0.isEmpty }
            let common = listed.first.map { first in first.filter { level in listed.allSatisfy { $0.contains(level) } } }
            options[0].thinkingLevels = common ?? codexCommonLevels
        }
        return options
    }

    static let codexCommonLevels = ["low", "medium", "high", "xhigh"]

    private static func readCodexDefaultModel(at path: String) -> String? {
        guard let text = try? String(contentsOfFile: path, encoding: .utf8) else { return nil }
        for raw in text.components(separatedBy: .newlines) {
            let line = raw.trimmingCharacters(in: .whitespaces)
            guard line.hasPrefix("model"), !line.hasPrefix("model_") else { continue }
            let parts = line.split(separator: "=", maxSplits: 1)
            guard parts.count == 2, parts[0].trimmingCharacters(in: .whitespaces) == "model" else { continue }
            let val = parts[1].trimmingCharacters(in: .whitespacesAndNewlines).trimmingCharacters(in: CharacterSet(charactersIn: "\"'"))
            if !val.isEmpty { return val }
        }
        return nil
    }

    private func fetchAntigravityModels() async -> [CLIModelOption] {
        guard let path = resolvedCLIPath else { return [] }
        guard let result = try? await Self.executeProcess(
            executablePath: path, arguments: ["models"], stdinText: nil, timeoutSeconds: 8, providerTitle: title
        ), result.exitCode == 0 else { return [] }
        let out = String(decoding: result.stdout, as: UTF8.self)
        return Self.groupThinkingVariants(Self.parseAntigravityModelsOutput(out))
    }

    func save(model: String, endpoint: String, key: String, for feature: AIProviderFeature = .describedExtension) throws {
        if isCLI {
            guard isCLIInstalled else {
                throw DescribedExtensionError.message("\(title) is not installed on this Mac.")
            }
            Self.defaults.set(rawValue, forKey: "\(feature.rawValue).Provider")
            return
        }
        let cleanModel = model.trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanEndpoint = endpoint.trimmingCharacters(in: .whitespacesAndNewlines)
        let cleanKey = key.trimmingCharacters(in: .whitespacesAndNewlines)
        _ = try requestURL(for: editableEndpoint ? cleanEndpoint : defaultEndpoint)
        guard !cleanModel.isEmpty, cleanModel.utf8.count <= 200 else {
            throw DescribedExtensionError.message("Enter the provider’s model ID.")
        }
        guard !requiresKey || !cleanKey.isEmpty else {
            throw DescribedExtensionError.message("Enter an API key for \(title).")
        }
        guard cleanKey.utf8.count <= 4096, cleanKey.unicodeScalars.allSatisfy({ !CharacterSet.controlCharacters.contains($0) }) else {
            throw DescribedExtensionError.message("Enter a valid API key.")
        }

        if try apiKey(for: feature) != cleanKey {
            let query = keychainQuery(for: feature)
            var status: OSStatus
            if cleanKey.isEmpty {
                status = SecItemDelete(query as CFDictionary)
                if status == errSecItemNotFound { status = errSecSuccess }
            } else {
                let value = Data(cleanKey.utf8)
                status = SecItemUpdate(query as CFDictionary, [kSecValueData as String: value] as CFDictionary)
                if status == errSecItemNotFound {
                    var attributes = query
                    attributes[kSecValueData as String] = value
                    status = SecItemAdd(attributes as CFDictionary, nil)
                }
            }
            guard status == errSecSuccess else {
                throw DescribedExtensionError.message("Safarium could not update the provider’s key in Keychain.")
            }
        }
        Self.defaults.set(rawValue, forKey: "\(feature.rawValue).Provider")
        Self.defaults.set(cleanModel, forKey: preference("Model", feature))
        if editableEndpoint {
            Self.defaults.set(cleanEndpoint, forKey: preference("Endpoint", feature))
        }
    }

    private func requestURL(for endpoint: String) throws -> URL {
        guard let url = URL(string: endpoint), let host = url.host?.lowercased(),
              url.user == nil, url.password == nil, url.fragment == nil, url.query == nil else {
            throw DescribedExtensionError.message("Enter a full API endpoint URL in Settings → AI.")
        }
        let loopback = ["localhost", "127.0.0.1", "::1", "[::1]"].contains(host)
        if self == .local {
            guard loopback, ["http", "https"].contains(url.scheme?.lowercased() ?? "") else {
                throw DescribedExtensionError.message("Use a localhost or loopback endpoint for the local model.")
            }
        } else if url.scheme?.lowercased() != "https" {
            throw DescribedExtensionError.message("Use an HTTPS URL for the AI provider.")
        }
        return url
    }

    func generate(description: String, currentHost: String?, prior: DescribedExtension?) async throws -> DescribedExtension {
        guard description.utf8.count <= 6000 else {
            throw DescribedExtensionError.message("Shorten your description to under 6,000 bytes and try again.")
        }
        let payload = PromptInput(description: description, currentHost: currentHost, previousExtension: prior)
        let input = String(decoding: try JSONEncoder().encode(payload), as: UTF8.self)
        let output = try await complete(input: input, instructions: Self.instructions, for: .describedExtension)
        return try DescribedExtension.parse(output, defaultHost: currentHost)
    }

    func complete(input: String, instructions: String, for feature: AIProviderFeature,
                  configuration: AIProviderFeature? = nil, endpointOverride: String? = nil,
                  timeout: TimeInterval = 90) async throws -> String {
        let providerSettings = configuration ?? feature
        let resultName = feature == .notifyMe ? "the notification setup" : "the extension"
        let model = model(for: providerSettings)
        if isCLI {
            return try await runCLI(input: input, instructions: instructions, model: model, feature: feature, timeout: timeout)
        }
        guard !model.isEmpty else {
            throw DescribedExtensionError.message("Choose a provider and save its model in Settings → AI.")
        }
        let key = try apiKey(for: providerSettings)
        guard !requiresKey || !key.isEmpty else {
            throw DescribedExtensionError.message("Save an API key for \(title) in Settings → AI.")
        }

        let url = try requestURL(for: endpointOverride ?? endpoint(for: providerSettings))
        var request = URLRequest(url: url, timeoutInterval: timeout)
        request.httpMethod = "POST"
        request.setValue("application/json", forHTTPHeaderField: "Content-Type")
        var body: [String: Any] = ["model": model, "messages": [["role": "user", "content": input]]]
        if self == .claude {
            body["system"] = instructions
            body["max_tokens"] = timeout < 30 ? 1024 : 8192
            request.setValue(key, forHTTPHeaderField: "x-api-key")
            request.setValue("2023-06-01", forHTTPHeaderField: "anthropic-version")
        } else {
            body["messages"] = [["role": "system", "content": instructions], ["role": "user", "content": input]]
            if !key.isEmpty { request.setValue("Bearer \(key)", forHTTPHeaderField: "Authorization") }
        }
        request.httpBody = try JSONSerialization.data(withJSONObject: body)

        let configuration = URLSessionConfiguration.ephemeral
        configuration.httpShouldSetCookies = false
        configuration.httpCookieStorage = nil
        configuration.urlCredentialStorage = nil
        configuration.timeoutIntervalForResource = timeout * 4 / 3
        let session = URLSession(configuration: configuration, delegate: ExtensionProviderSessionDelegate(), delegateQueue: nil)
        defer { session.finishTasksAndInvalidate() }
        let (bytes, response): (URLSession.AsyncBytes, URLResponse)
        do {
            (bytes, response) = try await session.bytes(for: request)
        } catch {
            try Task.checkCancellation()
            let message = (error as? URLError)?.code == .timedOut
                ? "\(title) timed out. Try again or choose a faster model."
                : "Could not reach \(title). Check the connection and the endpoint in Settings → AI."
            throw DescribedExtensionError.message(message)
        }
        guard let status = (response as? HTTPURLResponse)?.statusCode else {
            throw DescribedExtensionError.message("The AI provider returned an invalid response.")
        }
        switch status {
        case 200...299: break
        case 401, 403: throw DescribedExtensionError.message("\(title) rejected the API key or model access. Check Settings → AI.")
        case 404: throw DescribedExtensionError.message("\(title) could not find the model or endpoint. Check Settings → AI.")
        case 429: throw DescribedExtensionError.message("\(title) reached a rate or quota limit. Check your account or try again later.")
        case 500...599: throw DescribedExtensionError.message("\(title) is temporarily unavailable (HTTP \(status)).")
        default: throw DescribedExtensionError.message("\(title) rejected the request (HTTP \(status)). Check the model and endpoint in Settings → AI.")
        }

        var data = Data()
        do {
            for try await byte in bytes {
                guard data.count < 512_000 else {
                    throw DescribedExtensionError.message("The AI returned a response that was too large.")
                }
                data.append(byte)
            }
        } catch let error as DescribedExtensionError {
            throw error
        } catch {
            try Task.checkCancellation()
            throw DescribedExtensionError.message("The connection to \(title) ended before \(resultName) was ready. Try again.")
        }
        let envelope = try? JSONDecoder().decode(ProviderResponse.self, from: data)
        let choice = envelope?.choices?.first
        if envelope?.stop_reason == "max_tokens" || choice?.finish_reason == "length" {
            throw DescribedExtensionError.message("The AI stopped before completing \(resultName). Try a shorter request or another model.")
        }
        let output = self == .claude
            ? envelope?.content?.filter { $0.type == "text" }.compactMap(\.text).joined(separator: "\n")
            : choice?.message?.content
        guard let output, !output.isEmpty else {
            throw DescribedExtensionError.message("The AI returned no result for \(resultName). Check that the model supports text responses.")
        }
        return output
    }

    func cliArguments(for input: String, modelOverride: String? = nil, thinkingOverride: String? = nil, codexOutputURL: URL? = nil,
                      instructions: String? = nil, notificationSetup: Bool = false) -> (arguments: [String], stdinText: String?) {
        let instructions = instructions ?? Self.instructions
        let combined = "\(instructions)\n\nTask data JSON:\n\(input)\n\nReturn only the single JSON object with no extra text."
        let chosenModel = (modelOverride ?? model()).trimmingCharacters(in: .whitespacesAndNewlines)
        let thinking = (thinkingOverride ?? thinkingLevel()).trimmingCharacters(in: .whitespacesAndNewlines)
        switch self {
        case .antigravity:
            var args: [String] = []
            if !chosenModel.isEmpty { args.append(contentsOf: ["--model", chosenModel]) }
            if notificationSetup {
                let settings = #"{"permissions":{"deny":["read_file(*)","write_file(*)","read_url(*)","execute_url(*)","command(*)","mcp(*)"]}}"#
                args.append(contentsOf: ["--mode", "plan", "--sandbox", "--settings", settings])
            }
            args.append(contentsOf: ["--output-format", "text", "--disable-slash-commands", "--print", combined])
            return (args, nil)
        case .claudeCode:
            var args = [
                "-p", input,
                "--output-format", "text",
                "--tools", "",
                "--no-session-persistence",
                "--setting-sources", "",
                "--system-prompt", instructions,
            ]
            if !chosenModel.isEmpty { args.append(contentsOf: ["--model", chosenModel]) }
            if !thinking.isEmpty { args.append(contentsOf: ["--effort", thinking]) }
            return (args, nil)
        case .codex:
            var args = ["exec", "--skip-git-repo-check", "--sandbox", "read-only", "--color", "never"]
            if !chosenModel.isEmpty { args.append(contentsOf: ["--model", chosenModel]) }
            if !thinking.isEmpty { args.append(contentsOf: ["-c", "model_reasoning_effort=\"\(thinking)\""]) }
            if notificationSetup {
                args.append(contentsOf: [
                    "--ignore-user-config", "-c", "approval_policy=\"never\"", "-c", "web_search=\"disabled\"",
                    "--disable", "shell_tool", "--disable", "apps", "--disable", "plugins"
                ])
            }
            if let codexOutputURL {
                args.append(contentsOf: ["--output-last-message", codexOutputURL.path])
            }
            args.append("-")
            return (args, combined)
        default:
            return ([], nil)
        }
    }

    private func runCLI(input: String, instructions: String, model: String, feature: AIProviderFeature,
                        timeout: TimeInterval) async throws -> String {
        guard let executablePath = resolvedCLIPath else {
            throw DescribedExtensionError.message("\(title) is not installed on this Mac. Choose another provider in Settings → AI.")
        }
        let codexOutputURL: URL? = self == .codex
            ? FileManager.default.temporaryDirectory.appendingPathComponent("safarium-codex-\(UUID().uuidString).txt")
            : nil
        defer {
            if let codexOutputURL { try? FileManager.default.removeItem(at: codexOutputURL) }
        }
        let spec = cliArguments(for: input, modelOverride: model, thinkingOverride: usesThinkingFlag ? thinkingLevel(for: feature) : "",
                                codexOutputURL: codexOutputURL,
                                instructions: instructions, notificationSetup: feature == .notifyMe)
        let result = try await Self.executeProcess(
            executablePath: executablePath,
            arguments: spec.arguments,
            stdinText: spec.stdinText,
            timeoutSeconds: timeout,
            providerTitle: title
        )
        let stdoutText = String(decoding: result.stdout, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        let stderrText = String(decoding: result.stderr, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
        if result.exitCode != 0 {
            throw DescribedExtensionError.message(friendlyCLIError(stderr: stderrText, stdout: stdoutText, exitCode: result.exitCode))
        }
        if let codexOutputURL,
           let fileText = try? String(contentsOf: codexOutputURL, encoding: .utf8).trimmingCharacters(in: .whitespacesAndNewlines),
           !fileText.isEmpty {
            return fileText
        }
        guard !stdoutText.isEmpty else {
            throw DescribedExtensionError.message("\(title) returned no result. Make sure you are signed in and try again.")
        }
        return stdoutText
    }

    private func friendlyCLIError(stderr: String, stdout: String, exitCode: Int32) -> String {
        let combined = (stderr + "\n" + stdout).lowercased()
        if combined.contains("not logged in") || combined.contains("login") || combined.contains("sign in")
            || combined.contains("authenticate") || combined.contains("unauthorized") {
            return "Sign in to \(title) first, then try again."
        }
        if combined.contains("rate limit") || combined.contains("usage limit") || combined.contains("quota") || combined.contains("429") {
            return "\(title) reached a rate or quota limit. Try again later or switch providers in Settings → AI."
        }
        let firstLine = stderr
            .components(separatedBy: .newlines)
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines) }
            .first(where: { !$0.isEmpty && !$0.lowercased().hasPrefix("warning:") })
        if let firstLine, firstLine.count <= 180 {
            return "\(title) failed: \(firstLine)"
        }
        return "\(title) could not complete the request (exit \(exitCode)). Make sure you are signed in and try again."
    }

    private struct ProcessOutput: Sendable {
        let exitCode: Int32
        let stdout: Data
        let stderr: Data
    }

    private static func executeProcess(
        executablePath: String,
        arguments: [String],
        stdinText: String?,
        timeoutSeconds: TimeInterval,
        providerTitle: String
    ) async throws -> ProcessOutput {
        let process = Process()
        process.executableURL = URL(fileURLWithPath: executablePath)
        process.arguments = arguments
        process.currentDirectoryURL = FileManager.default.temporaryDirectory

        var env = ProcessInfo.processInfo.environment
        env["PATH"] = cliSearchDirectories.joined(separator: ":")
        env["TERM"] = "xterm-256color"
        env["NO_COLOR"] = "1"
        process.environment = env

        let stdoutPipe = Pipe()
        let stderrPipe = Pipe()
        process.standardOutput = stdoutPipe
        process.standardError = stderrPipe
        let stdinPipe = Pipe()
        process.standardInput = stdinPipe

        let state = CLIProcessState(process: process)

        return try await withTaskCancellationHandler {
            try await withCheckedThrowingContinuation { continuation in
                let stdoutQueue = DispatchQueue(label: "com.safarium.cli.stdout")
                let stderrQueue = DispatchQueue(label: "com.safarium.cli.stderr")
                let readGroup = DispatchGroup()
                let stdoutBox = LockedDataBox()
                let stderrBox = LockedDataBox()

                process.terminationHandler = { proc in
                    readGroup.notify(queue: DispatchQueue.global(qos: .userInitiated)) {
                        state.cancelTimeout()
                        if state.consumeTimedOut() {
                            continuation.resume(throwing: DescribedExtensionError.message("\(providerTitle) timed out. Try again."))
                        } else if state.consumeCancelled() {
                            continuation.resume(throwing: CancellationError())
                        } else {
                            continuation.resume(returning: ProcessOutput(
                                exitCode: proc.terminationStatus,
                                stdout: stdoutBox.value,
                                stderr: stderrBox.value
                            ))
                        }
                    }
                }

                do {
                    try process.run()
                } catch {
                    continuation.resume(throwing: DescribedExtensionError.message("Could not launch \(providerTitle). Check Settings → AI."))
                    return
                }

                // Feed stdin (if any) and close immediately so the CLI never waits for interactive input.
                if let stdinText, let data = stdinText.data(using: .utf8) {
                    try? stdinPipe.fileHandleForWriting.write(contentsOf: data)
                }
                try? stdinPipe.fileHandleForWriting.close()

                // Drain stdout and stderr concurrently to avoid pipe-buffer deadlocks.
                readGroup.enter()
                stdoutQueue.async {
                    stdoutBox.set(Self.readBounded(from: stdoutPipe.fileHandleForReading, limit: 512_000))
                    readGroup.leave()
                }
                readGroup.enter()
                stderrQueue.async {
                    stderrBox.set(Self.readBounded(from: stderrPipe.fileHandleForReading, limit: 128_000))
                    readGroup.leave()
                }

                state.scheduleTimeout(seconds: timeoutSeconds)
            }
        } onCancel: {
            state.cancelProcess()
        }
    }

    private static func readBounded(from handle: FileHandle, limit: Int) -> Data {
        var collected = Data()
        while true {
            let chunk = (try? handle.read(upToCount: 16_384)) ?? Data()
            if chunk.isEmpty { break }
            if collected.count < limit {
                let remaining = limit - collected.count
                collected.append(chunk.prefix(remaining))
            }
        }
        try? handle.close()
        return collected
    }

    private struct PromptInput: Encodable {
        let description: String
        let currentHost: String?
        let previousExtension: DescribedExtension?
    }

    private struct ProviderResponse: Decodable {
        struct Choice: Decodable {
            struct Message: Decodable { let content: String? }
            let finish_reason: String?
            let message: Message?
        }
        struct Block: Decodable {
            let type: String
            let text: String?
        }
        let choices: [Choice]?
        let content: [Block]?
        let stop_reason: String?
    }

    private static let instructions = """
    You build real, working Chrome Manifest V3 browser extensions for Safarium.
    Return ONLY ONE valid JSON object with no markdown fences and no surrounding prose.

    Required JSON schema:
    {
      "name": "Short Extension Name",
      "summary": "Brief one-sentence description of what the extension does.",
      "sites": ["*"],
      "files": {
        "manifest.json": "{\\"manifest_version\\":3,\\"name\\":\\"Short Extension Name\\",\\"version\\":\\"1.0\\",\\"description\\":\\"...\\",\\"action\\":{\\"default_title\\":\\"Short Extension Name\\",\\"default_popup\\":\\"popup.html\\"},\\"content_scripts\\":[{\\"matches\\":[\\"<all_urls>\\"],\\"css\\":[\\"style.css\\"],\\"run_at\\":\\"document_start\\"}]}",
        "popup.html": "<!doctype html><html><head><meta charset=\\"utf-8\\"><style>body{margin:0;padding:14px;width:240px;font:13px -apple-system,sans-serif;}</style></head><body>...</body></html>",
        "style.css": "html, body { background-color: red !important; }"
      }
    }

    Rules:
    - Implement the user's request directly using real Manifest V3 files (manifest.json, popup.html, popup.js, CSS, JS, background.js as needed).
    - ALWAYS include "action": {"default_title": "...", "default_popup": "popup.html"} in manifest.json AND provide a real, clean, self-contained popup.html (with popup.js if interactive, such as an on/off toggle, controls, or live status relevant to the extension) so clicking the toolbar icon always opens a real extension popup.
    - Every file path referenced in manifest.json (content_scripts js/css, action.default_popup, background.service_worker, options_page) MUST be included as a key in "files".
    - All paths in "files" must be clean relative paths (no leading "/", no "..").
    - Make extensions self-contained with inline/local code only (no external CDN scripts or remote URLs; remember MV3 CSP forbids inline <script> in popup.html so put popup scripts in popup.js).
    - For "sites": use ["*"] when the request applies generally to web pages, or exact lowercase hostnames like ["reddit.com"] when targeting specific sites, or [] to target currentHost.
    - Use a plain "name" (max 60 bytes) and plain "summary" (max 180 bytes).
    - When "previousExtension" is provided, return the complete updated JSON object with all files needed for the revised extension.
    """
}

private final class ExtensionProviderSessionDelegate: NSObject, URLSessionTaskDelegate, Sendable {
    func urlSession(
        _ session: URLSession, task: URLSessionTask, willPerformHTTPRedirection response: HTTPURLResponse,
        newRequest request: URLRequest, completionHandler: @escaping @Sendable (URLRequest?) -> Void
    ) {
        completionHandler(nil)
    }
}

private final class CLIModelCache: @unchecked Sendable {
    static let shared = CLIModelCache()
    private let lock = NSLock()
    private var cache: [DescribedExtensionProvider: [CLIModelOption]] = [:]

    func get(for provider: DescribedExtensionProvider) -> [CLIModelOption]? {
        lock.lock()
        defer { lock.unlock() }
        return cache[provider]
    }

    func set(_ models: [CLIModelOption], for provider: DescribedExtensionProvider) {
        lock.lock()
        cache[provider] = models
        lock.unlock()
    }
}

private final class LockedDataBox: @unchecked Sendable {
    private let lock = NSLock()
    private var storage = Data()
    var value: Data {
        lock.lock()
        defer { lock.unlock() }
        return storage
    }
    func set(_ data: Data) {
        lock.lock()
        storage = data
        lock.unlock()
    }
}

private final class CLIProcessState: @unchecked Sendable {
    private let lock = NSLock()
    private let process: Process
    private var timer: DispatchSourceTimer?
    private var timedOut = false
    private var cancelled = false

    init(process: Process) {
        self.process = process
    }

    func scheduleTimeout(seconds: TimeInterval) {
        let timer = DispatchSource.makeTimerSource(queue: DispatchQueue.global(qos: .userInitiated))
        timer.schedule(deadline: .now() + seconds)
        timer.setEventHandler { [weak self] in
            guard let self else { return }
            self.lock.lock()
            self.timedOut = true
            let running = self.process.isRunning
            self.lock.unlock()
            if running { self.process.terminate() }
        }
        lock.lock()
        self.timer = timer
        lock.unlock()
        timer.resume()
    }

    func cancelTimeout() {
        lock.lock()
        let active = timer
        timer = nil
        lock.unlock()
        active?.cancel()
    }

    func cancelProcess() {
        lock.lock()
        cancelled = true
        let running = process.isRunning
        let active = timer
        timer = nil
        lock.unlock()
        active?.cancel()
        if running { process.terminate() }
    }

    func consumeTimedOut() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return timedOut
    }

    func consumeCancelled() -> Bool {
        lock.lock()
        defer { lock.unlock() }
        return cancelled
    }
}
