import Foundation

enum DescribedExtensionError: LocalizedError {
    case message(String)

    var errorDescription: String? {
        switch self {
        case .message(let message): return message
        }
    }
}

struct DescribedExtension: Codable, Equatable {
    static let allWebsitesToken = "*"
    static let maxFileCount = 24
    static let maxTotalBytes = 512_000

    var name: String
    let summary: String
    let sites: [String]
    let files: [String: String]

    static func host(for url: URL?) -> String? {
        guard let url, ["http", "https"].contains(url.scheme?.lowercased() ?? ""),
              let host = url.host?.lowercased(), isValidHost(host) else { return nil }
        return host
    }

    static func isValidHost(_ host: String) -> Bool {
        host.utf8.count <= 253 && host.range(
            of: #"\A(?:[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\.)*[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?\z"#,
            options: .regularExpression
        ) != nil
    }

    static func isValidSite(_ site: String) -> Bool {
        site == allWebsitesToken || isValidHost(site)
    }

    static func displayLabel(forSite site: String) -> String {
        site == allWebsitesToken ? "All websites" : site
    }

    static func isValidRelativePath(_ path: String) -> Bool {
        guard !path.isEmpty, path.utf8.count <= 200,
              !path.hasPrefix("/"), !path.hasPrefix("\\"),
              !path.contains("\0"), !path.contains("\\"),
              path != DescribedExtensionDraft.metadataFilename else { return false }
        let parts = path.split(separator: "/", omittingEmptySubsequences: false)
        guard !parts.isEmpty else { return false }
        for part in parts {
            if part.isEmpty || part == "." || part == ".." { return false }
        }
        return true
    }

    private static func isPlainText(_ text: String, length: Int) -> Bool {
        !text.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty && text.utf8.count <= length
            && text.unicodeScalars.allSatisfy { !CharacterSet.controlCharacters.contains($0) }
    }

    func validate() throws {
        guard Self.isPlainText(name, length: 60), Self.isPlainText(summary, length: 180) else {
            throw DescribedExtensionError.message("The AI returned an invalid extension name or summary.")
        }
        guard (1...12).contains(sites.count), Set(sites).count == sites.count,
              sites.allSatisfy(Self.isValidSite) else {
            throw DescribedExtensionError.message("The AI returned invalid target websites for the extension.")
        }
        guard (1...Self.maxFileCount).contains(files.count) else {
            throw DescribedExtensionError.message("The AI did not return a valid extension file set.")
        }
        var totalBytes = 0
        for (path, content) in files {
            guard Self.isValidRelativePath(path) else {
                throw DescribedExtensionError.message("The AI returned an invalid file path in the extension package.")
            }
            totalBytes += path.utf8.count + content.utf8.count
            guard totalBytes <= Self.maxTotalBytes else {
                throw DescribedExtensionError.message("The generated extension package is too large.")
            }
        }
        guard let manifestText = files["manifest.json"],
              let manifestData = manifestText.data(using: .utf8),
              let manifest = (try? JSONSerialization.jsonObject(with: manifestData)) as? [String: Any],
              (manifest["manifest_version"] as? Int) == 3 else {
            throw DescribedExtensionError.message("The AI did not return a valid Manifest V3 manifest.json.")
        }
        guard let action = manifest["action"] as? [String: Any],
              let popupPath = action["default_popup"] as? String,
              Self.isValidRelativePath(popupPath),
              files[popupPath] != nil else {
            throw DescribedExtensionError.message("The AI did not include a popup page (action.default_popup) for the extension.")
        }
        for referenced in Self.referencedLocalFiles(in: manifest) {
            guard Self.isValidRelativePath(referenced), files[referenced] != nil else {
                throw DescribedExtensionError.message("The generated manifest references missing file “\(referenced)”.")
            }
        }
    }

    private static func referencedLocalFiles(in manifest: [String: Any]) -> [String] {
        var paths: [String] = []
        if let scripts = manifest["content_scripts"] as? [[String: Any]] {
            for entry in scripts {
                if let js = entry["js"] as? [String] { paths.append(contentsOf: js) }
                if let css = entry["css"] as? [String] { paths.append(contentsOf: css) }
            }
        }
        if let action = manifest["action"] as? [String: Any],
           let popup = action["default_popup"] as? String, !popup.isEmpty {
            paths.append(popup)
        }
        if let bg = manifest["background"] as? [String: Any],
           let sw = bg["service_worker"] as? String, !sw.isEmpty {
            paths.append(sw)
        }
        if let opts = manifest["options_page"] as? String, !opts.isEmpty {
            paths.append(opts)
        }
        if let optsUI = manifest["options_ui"] as? [String: Any],
           let page = optsUI["page"] as? String, !page.isEmpty {
            paths.append(page)
        }
        return paths
    }

    static func parse(_ response: String, defaultHost: String?) throws -> Self {
        let json = extractJSONObject(from: response)
        guard json.utf8.count <= maxTotalBytes, let data = json.data(using: .utf8),
              let object = (try? JSONSerialization.jsonObject(with: data)) as? [String: Any] else {
            throw DescribedExtensionError.message("The AI did not return the expected extension format. Try again or choose another model.")
        }
        guard let rawName = object["name"] as? String,
              let rawSummary = object["summary"] as? String,
              let rawFiles = object["files"] as? [String: String] else {
            throw DescribedExtensionError.message("The AI did not return the expected extension format. Try again or choose another model.")
        }

        let name = rawName.trimmingCharacters(in: .whitespacesAndNewlines)
        let summary = rawSummary.trimmingCharacters(in: .whitespacesAndNewlines)
        var normalizedFiles: [String: String] = [:]
        for (rawPath, content) in rawFiles {
            let cleanPath = rawPath.hasPrefix("./") ? String(rawPath.dropFirst(2)) : rawPath
            normalizedFiles[cleanPath] = content
        }

        let rawSites = (object["sites"] as? [String] ?? [])
            .map { $0.trimmingCharacters(in: .whitespacesAndNewlines).lowercased() }
            .filter { !$0.isEmpty }
        var dedupedSites: [String] = []
        var seenSites = Set<String>()
        for site in rawSites {
            let normalized: String
            if site == "<all_urls>" || site == "*://*/*" || site == "all" || site == "*" {
                normalized = allWebsitesToken
            } else {
                normalized = site
            }
            if seenSites.insert(normalized).inserted {
                dedupedSites.append(normalized)
            }
        }
        if dedupedSites.contains(allWebsitesToken) {
            dedupedSites = [allWebsitesToken]
        } else if dedupedSites.isEmpty {
            if let defaultHost {
                dedupedSites = [defaultHost]
            } else {
                dedupedSites = [allWebsitesToken]
            }
        }

        let resolved = Self(name: name, summary: summary, sites: dedupedSites, files: normalizedFiles)
        try resolved.validate()
        return resolved
    }

    private static func extractJSONObject(from response: String) -> String {
        let source = response.trimmingCharacters(in: .whitespacesAndNewlines)
        let lines = source.components(separatedBy: .newlines)
        if lines.last == "```" && (lines.first == "```json" || lines.first == "```") {
            return lines.dropFirst().dropLast().joined(separator: "\n").trimmingCharacters(in: .whitespacesAndNewlines)
        }
        if source.first == "{" && source.last == "}" {
            return source
        }
        if let start = source.firstIndex(of: "{"), let end = source.lastIndex(of: "}"), start < end {
            return String(source[start...end])
        }
        return source
    }
}

struct DescribedExtensionDraft: Codable, Equatable {
    static let metadataFilename = "safarium-described-extension.json"

    let id: UUID
    var revision: Int
    var plan: DescribedExtension
    var allowedSites: Set<String>

    init(plan: DescribedExtension, prior: Self?) {
        id = prior?.id ?? UUID()
        revision = prior?.revision ?? 1
        self.plan = plan
        if let prior {
            let kept = prior.allowedSites.intersection(plan.sites)
            allowedSites = kept.isEmpty ? Set(plan.sites) : kept
        } else {
            allowedSites = Set(plan.sites)
        }
    }

    static func read(at path: String) -> Self? {
        guard !path.isEmpty else { return nil }
        let url = URL(fileURLWithPath: path).appendingPathComponent(metadataFilename)
        guard let size = try? url.resourceValues(forKeys: [.fileSizeKey]).fileSize,
              size <= DescribedExtension.maxTotalBytes + 65_536,
              let data = try? Data(contentsOf: url),
              let draft = try? JSONDecoder().decode(Self.self, from: data),
              (1...65535).contains(draft.revision), draft.allowedSites.isSubset(of: draft.plan.sites),
              (try? draft.plan.validate()) != nil else { return nil }
        return draft
    }

    static func matchPatterns(for allowedSites: Set<String>) -> [String] {
        guard !allowedSites.isEmpty else { return [] }
        if allowedSites.contains(DescribedExtension.allWebsitesToken) {
            return ["<all_urls>"]
        }
        return allowedSites.sorted().flatMap { host in
            ["https://\(host)/*", "http://\(host)/*", "https://*.\(host)/*", "http://*.\(host)/*"]
        }
    }

    func writePackage(to directory: URL) throws {
        try plan.validate()
        guard allowedSites.isSubset(of: plan.sites), (1...65535).contains(revision) else {
            throw DescribedExtensionError.message("The extension has invalid permissions or has reached its update limit.")
        }
        guard let manifestText = plan.files["manifest.json"],
              let manifestData = manifestText.data(using: .utf8),
              var manifest = (try? JSONSerialization.jsonObject(with: manifestData)) as? [String: Any] else {
            throw DescribedExtensionError.message("The extension is missing a valid manifest.json.")
        }

        let matches = Self.matchPatterns(for: allowedSites)
        manifest["manifest_version"] = 3
        manifest["name"] = plan.name
        manifest["version"] = "1.\(revision)"
        manifest["description"] = plan.summary
        manifest["incognito"] = "not_allowed"

        if let rawScripts = manifest["content_scripts"] as? [[String: Any]] {
            if matches.isEmpty {
                manifest.removeValue(forKey: "content_scripts")
            } else {
                manifest["content_scripts"] = rawScripts.map { script -> [String: Any] in
                    var updated = script
                    updated["matches"] = matches
                    return updated
                }
            }
        }
        if manifest["host_permissions"] != nil {
            if matches.isEmpty {
                manifest.removeValue(forKey: "host_permissions")
            } else {
                manifest["host_permissions"] = matches
            }
        }

        let fm = FileManager.default
        try fm.createDirectory(at: directory, withIntermediateDirectories: true)

        for (relativePath, content) in plan.files where relativePath != "manifest.json" {
            let dest = directory.appendingPathComponent(relativePath)
            try fm.createDirectory(at: dest.deletingLastPathComponent(), withIntermediateDirectories: true)
            try Data(content.utf8).write(to: dest, options: .atomic)
        }

        try JSONSerialization.data(withJSONObject: manifest, options: [.prettyPrinted, .sortedKeys])
            .write(to: directory.appendingPathComponent("manifest.json"), options: .atomic)

        let metadataData = try JSONEncoder().encode(self)
        try metadataData.write(to: directory.appendingPathComponent(Self.metadataFilename), options: .atomic)
    }
}
