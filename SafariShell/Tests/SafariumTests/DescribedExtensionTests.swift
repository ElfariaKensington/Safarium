import Foundation
import XCTest
@testable import Safarium

final class DescribedExtensionTests: HermeticTestCase {
    private func sampleMV3JSON(
        name: String = "Red Background",
        summary: String = "Turns page backgrounds red.",
        sites: [String] = ["*"],
        files: [String: String]? = nil
    ) throws -> String {
        let defaultFiles: [String: String] = [
            "manifest.json": #"{"manifest_version":3,"name":"Red Background","version":"1.0","action":{"default_title":"Red Background","default_popup":"popup.html"},"content_scripts":[{"matches":["<all_urls>"],"css":["style.css"],"run_at":"document_start"}]}"#,
            "popup.html": "<!doctype html><html><body>Red Background active</body></html>",
            "style.css": "html, body { background-color: #b91c1c !important; }",
        ]
        let payload: [String: Any] = [
            "name": name,
            "summary": summary,
            "sites": sites,
            "files": files ?? defaultFiles,
        ]
        let data = try JSONSerialization.data(withJSONObject: payload)
        return String(decoding: data, as: UTF8.self)
    }

    func testFencedMV3PlanUsesCurrentHostWhenSitesEmpty() throws {
        let json = try sampleMV3JSON(sites: [])
        let plan = try DescribedExtension.parse("```json\n" + json + "\n```", defaultHost: "example.com")

        XCTAssertEqual(plan.name, "Red Background")
        XCTAssertEqual(plan.sites, ["example.com"])
        XCTAssertNotNil(plan.files["manifest.json"])
        XCTAssertNotNil(plan.files["style.css"])

        // When defaultHost is nil and sites is empty, defaults to all websites ("*").
        let globalPlan = try DescribedExtension.parse(json, defaultHost: nil)
        XCTAssertEqual(globalPlan.sites, ["*"])
    }

    func testRejectsMalformedFormatMissingManifestPathTraversalAndMissingFiles() throws {
        let missingManifest = try sampleMV3JSON(files: ["style.css": "body { color: red; }"])
        let mv2Manifest = try sampleMV3JSON(files: [
            "manifest.json": #"{"manifest_version":2,"name":"Old","version":"1.0"}"#,
        ])
        let missingReferencedCSS = try sampleMV3JSON(files: [
            "manifest.json": #"{"manifest_version":3,"name":"Broken","version":"1.0","content_scripts":[{"matches":["<all_urls>"],"css":["missing.css"]}]}"#,
        ])
        let pathTraversal = try sampleMV3JSON(files: [
            "manifest.json": #"{"manifest_version":3,"name":"Bad","version":"1.0"}"#,
            "../escape.js": "console.log(1)",
        ])
        let missingPopup = try sampleMV3JSON(files: [
            "manifest.json": #"{"manifest_version":3,"name":"No Popup","version":"1.0","content_scripts":[{"matches":["<all_urls>"],"css":["style.css"]}]}"#,
            "style.css": "body { background: red; }",
        ])
        let unsupportedReply = #"{"unsupported":"Not supported"}"#

        let badResponses = [
            "Here is your extension.",
            missingManifest,
            mv2Manifest,
            missingReferencedCSS,
            pathTraversal,
            missingPopup,
            unsupportedReply,
        ]
        for answer in badResponses {
            XCTAssertThrowsError(try DescribedExtension.parse(answer, defaultHost: nil), answer)
        }
    }

    func testWritePackageWritesRealMV3FilesAndEnforcesAllowedSites() throws {
        let first = try DescribedExtension.parse(
            try sampleMV3JSON(sites: ["example.com", "example.org"]),
            defaultHost: nil
        )
        var installed = DescribedExtensionDraft(plan: first, prior: nil)
        installed.allowedSites = ["example.com"]

        let second = try DescribedExtension.parse(
            try sampleMV3JSON(name: "Updated Red", sites: ["example.com", "example.org", "example.net"]),
            defaultHost: nil
        )
        let revision = DescribedExtensionDraft(plan: second, prior: installed)
        XCTAssertEqual(revision.id, installed.id)
        XCTAssertEqual(revision.allowedSites, ["example.com"])

        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        try revision.writePackage(to: directory)

        let manifestData = try Data(contentsOf: directory.appendingPathComponent("manifest.json"))
        let manifest = try XCTUnwrap(JSONSerialization.jsonObject(with: manifestData) as? [String: Any])
        let scripts = try XCTUnwrap(manifest["content_scripts"] as? [[String: Any]])
        XCTAssertEqual(manifest["manifest_version"] as? Int, 3)
        XCTAssertEqual(manifest["name"] as? String, "Updated Red")
        XCTAssertEqual(manifest["incognito"] as? String, "not_allowed")
        XCTAssertEqual(
            scripts.first?["matches"] as? [String],
            ["https://example.com/*", "http://example.com/*", "https://*.example.com/*", "http://*.example.com/*"]
        )
        let css = try String(contentsOf: directory.appendingPathComponent("style.css"), encoding: .utf8)
        XCTAssertTrue(css.contains("#b91c1c"))
        XCTAssertEqual(DescribedExtensionDraft.read(at: directory.path), revision)
    }

    func testDeniedSitesRemoveContentScriptsAndHostPermissions() throws {
        let files: [String: String] = [
            "manifest.json": #"{"manifest_version":3,"name":"Popup + Style","version":"1.0","host_permissions":["<all_urls>"],"action":{"default_popup":"popup.html"},"content_scripts":[{"matches":["<all_urls>"],"css":["style.css"]}]}"#,
            "style.css": "body { background: red !important; }",
            "popup.html": "<!doctype html><html><body>Hi</body></html>",
        ]
        let plan = try DescribedExtension.parse(try sampleMV3JSON(sites: ["example.com"], files: files), defaultHost: nil)
        var draft = DescribedExtensionDraft(plan: plan, prior: nil)
        draft.allowedSites.removeAll()
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString, isDirectory: true)
        defer { try? FileManager.default.removeItem(at: directory) }
        try draft.writePackage(to: directory)

        let data = try Data(contentsOf: directory.appendingPathComponent("manifest.json"))
        let manifest = try XCTUnwrap(JSONSerialization.jsonObject(with: data) as? [String: Any])
        XCTAssertNil(manifest["content_scripts"])
        XCTAssertNil(manifest["host_permissions"])
        XCTAssertNotNil(manifest["action"])
    }

    func testCLIProvidersRequireNoAPIKeyOrEndpointAndBuildCleanArguments() throws {
        let cliProviders: [DescribedExtensionProvider] = [.antigravity, .claudeCode, .codex]
        for provider in cliProviders {
            XCTAssertTrue(provider.isCLI)
            XCTAssertFalse(provider.requiresKey)
            XCTAssertFalse(provider.editableEndpoint)
            XCTAssertNotNil(provider.cliBinaryName)
            let spec = provider.cliArguments(
                for: #"{"description":"turn pages red","currentHost":"example.com"}"#,
                codexOutputURL: URL(fileURLWithPath: "/tmp/test-codex.txt")
            )
            XCTAssertFalse(spec.arguments.isEmpty)
        }
        XCTAssertTrue(DescribedExtensionProvider.claudeCode.cliArguments(for: "{}").arguments.contains("--no-session-persistence"))
        XCTAssertTrue(DescribedExtensionProvider.antigravity.cliArguments(for: "{}").arguments.contains("--print"))
        let codexSpec = DescribedExtensionProvider.codex.cliArguments(for: "{}", modelOverride: "gpt-6.2-sol", codexOutputURL: URL(fileURLWithPath: "/tmp/out.txt"))
        XCTAssertEqual(codexSpec.arguments.first, "exec")
        XCTAssertTrue(codexSpec.arguments.contains("--skip-git-repo-check"))
        XCTAssertTrue(codexSpec.arguments.contains("--model"))
        XCTAssertTrue(codexSpec.arguments.contains("gpt-6.2-sol"))
        XCTAssertNotNil(codexSpec.stdinText)

        let agyParsed = DescribedExtensionProvider.parseAntigravityModelsOutput("Fetching...\ngemini-4-hydrogen-high\tGemini 4 Hydrogen (High)\nclaude-sonnet-5-5-high\tClaude Sonnet 5.5 (High)\n")
        XCTAssertEqual(agyParsed.map(\.id), ["", "gemini-4-hydrogen-high", "claude-sonnet-5-5-high"])
        XCTAssertEqual(agyParsed.map(\.title), ["Automatic (default)", "Gemini 4 Hydrogen (High)", "Claude Sonnet 5.5 (High)"])
    }

    func testThinkingLevelsPerCLI() {
        let raw = DescribedExtensionProvider.parseAntigravityModelsOutput("""
        Fetching available models...
        gemini-4-neon-high	Gemini 4 Neon (High)
        gemini-4-neon-xhigh	Gemini 4 Neon (XHigh)
        gemini-4-neon-low	Gemini 4 Neon (Low)
        gemini-pro-orchestrator	Orchestrator (Carbon)
        claude-opus-5-5-medium	Claude Opus 5.5 (Medium)
        claude-opus-5-5-high	Claude Opus 5.5 (High)
        """)
        let grouped = DescribedExtensionProvider.groupThinkingVariants(raw)
        XCTAssertEqual(grouped.map(\.id), ["", "gemini-4-neon", "gemini-pro-orchestrator", "claude-opus-5-5"])
        XCTAssertEqual(grouped.map(\.title), ["Automatic (default)", "Gemini 4 Neon", "Orchestrator (Carbon)", "Claude Opus 5.5"])
        XCTAssertEqual(grouped[1].thinkingLevels, ["low", "high", "xhigh"])
        XCTAssertEqual(grouped[1].defaultThinking, "high")
        XCTAssertTrue(grouped[2].thinkingLevels.isEmpty)
        XCTAssertEqual(grouped[3].thinkingLevels, ["medium", "high"])
        XCTAssertNil(DescribedExtensionProvider.splitThinkingSuffix("gemini-pro-orchestrator"))
        XCTAssertEqual(DescribedExtensionProvider.splitThinkingSuffix("claude-opus-5-5-xhigh")?.base, "claude-opus-5-5")

        XCTAssertTrue(DescribedExtensionProvider.fallbackCLIModels(for: .claudeCode).allSatisfy { !$0.thinkingLevels.isEmpty })
        let claude = DescribedExtensionProvider.claudeCode.cliArguments(for: "{}", modelOverride: "opus", thinkingOverride: "xhigh").arguments
        XCTAssertEqual(Array(claude.suffix(2)), ["--effort", "xhigh"])
        XCTAssertFalse(DescribedExtensionProvider.claudeCode.cliArguments(for: "{}", thinkingOverride: "").arguments.contains("--effort"))
        let codex = DescribedExtensionProvider.codex.cliArguments(for: "{}", modelOverride: "gpt-6-luna", thinkingOverride: "max").arguments
        XCTAssertTrue(codex.contains("model_reasoning_effort=\"max\""))
        XCTAssertFalse(DescribedExtensionProvider.allCases.map(\.rawValue).contains("geminiCLI"))
        XCTAssertNil(DescribedExtensionProvider(rawValue: "geminiCLI"))
    }

    func testExtractsJSONObjectFromCLIResponseWithBriefPreamble() throws {
        let inner = try sampleMV3JSON(sites: ["example.com"])
        let response = "Here is the extension:\n```json\n\(inner)\n```"
        let plan = try DescribedExtension.parse(response, defaultHost: nil)
        XCTAssertEqual(plan.name, "Red Background")
        XCTAssertEqual(plan.sites, ["example.com"])
    }
}
