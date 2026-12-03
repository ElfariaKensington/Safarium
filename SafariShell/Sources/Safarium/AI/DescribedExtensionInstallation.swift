import Foundation

@MainActor
enum DescribedExtensionInstallation {
    private static var changing: Set<UUID> = []

    static func install(
        _ draft: DescribedExtensionDraft,
        replacing extensionID: String?,
        in engine: BrowserEngine
    ) async throws -> String {
        try beginChange(draft.id)
        defer { changing.remove(draft.id) }

        var package = draft
        if let extensionID {
            let current = try installedDraft(withID: extensionID, matching: draft, in: engine)
            package.revision = current.revision + 1
        }

        let support = try FileManager.default.url(
            for: .applicationSupportDirectory, in: .userDomainMask, appropriateFor: nil, create: true
        )
        // The source path determines the unpacked package identity in BrowserCore.
        let directory = support.appendingPathComponent("Safarium/DescribedExtensionStaging", isDirectory: true)
            .appendingPathComponent(draft.id.uuidString, isDirectory: true)
        if FileManager.default.fileExists(atPath: directory.path) {
            try FileManager.default.removeItem(at: directory)
        }
        defer { try? FileManager.default.removeItem(at: directory) }
        try package.writePackage(to: directory)
        return try await withCheckedThrowingContinuation { continuation in
            engine.installDescribedExtensionPackage(atPath: directory.path) { result in
                continuation.resume(with: result)
            }
        }
    }

    static func delete(_ draft: DescribedExtensionDraft, extensionID: String, in engine: BrowserEngine) async throws {
        try beginChange(draft.id)
        defer { changing.remove(draft.id) }
        _ = try installedDraft(withID: extensionID, matching: draft, in: engine)
        try await withCheckedThrowingContinuation { continuation in
            engine.deleteDescribedExtension(withID: extensionID) { result in
                continuation.resume(with: result)
            }
        }
    }

    private static func beginChange(_ id: UUID) throws {
        guard changing.insert(id).inserted else {
            throw DescribedExtensionError.message("An update for this extension is already in progress.")
        }
    }

    private static func installedDraft(
        withID id: String, matching draft: DescribedExtensionDraft, in engine: BrowserEngine
    ) throws -> DescribedExtensionDraft {
        guard let item = engine.installedExtensions().first(where: { $0.id == id }),
              let current = DescribedExtensionDraft.read(at: item.installPath),
              current.id == draft.id, current.revision == draft.revision else {
            throw DescribedExtensionError.message("This extension changed in another window. Open Edit Extension again.")
        }
        return current
    }
}
