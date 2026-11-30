import Foundation

/// Settings and approvals for the AI gate (Settings > AI). Everything lives in UserDefaults so the Settings
/// pane and the gate stay in sync through `AIGateStore.didChange`.
final class AIGateStore {
    static let shared = AIGateStore()
    static let didChange = Notification.Name("SafariumAIGateStoreDidChange")

    enum Policy: Int, CaseIterable {
        case ask = 0            // unknown AIs trigger a permission prompt
        case approvedOnly = 1   // only AIs approved before; others are refused without a prompt
        case allowAll = 2       // every local AI is let in without asking

        var title: String {
            switch self {
            case .ask: return "Ask for each new AI"
            case .approvedOnly: return "Only AIs I've approved"
            case .allowAll: return "Allow all AIs without asking"
            }
        }
    }

    /// An AI the user chose "Always allow" for. `key` = executable path + declared name.
    struct ApprovedClient: Codable, Equatable {
        var key: String
        var name: String
        var executable: String
        var app: String
        var approvedAt: Date
        var lastUsed: Date?
    }

    enum Key {
        static let enabled = "Safarium.AIGate.Enabled"
        static let policy = "Safarium.AIGate.Policy"
        static let allowPrivate = "Safarium.AIGate.AllowPrivateWindows"
        static let allowScripts = "Safarium.AIGate.AllowPageScripts"
        static let approved = "Safarium.AIGate.Approved.v1"
    }

    private let defaults = UserDefaults.standard

    var enabled: Bool {
        get { defaults.object(forKey: Key.enabled) as? Bool ?? true }
        set { defaults.set(newValue, forKey: Key.enabled); changed() }
    }
    var policy: Policy {
        get { Policy(rawValue: defaults.integer(forKey: Key.policy)) ?? .ask }
        set { defaults.set(newValue.rawValue, forKey: Key.policy); changed() }
    }
    var allowPrivateWindows: Bool {
        get { defaults.object(forKey: Key.allowPrivate) as? Bool ?? false }
        set { defaults.set(newValue, forKey: Key.allowPrivate); changed() }
    }
    var allowPageScripts: Bool {
        get { defaults.object(forKey: Key.allowScripts) as? Bool ?? true }
        set { defaults.set(newValue, forKey: Key.allowScripts); changed() }
    }

    var approvedClients: [ApprovedClient] {
        guard let data = defaults.data(forKey: Key.approved),
              let list = try? JSONDecoder().decode([ApprovedClient].self, from: data) else { return [] }
        return list
    }

    func isApproved(key: String) -> Bool { approvedClients.contains { $0.key == key } }

    func approve(_ client: ApprovedClient) {
        var list = approvedClients.filter { $0.key != client.key }
        list.append(client)
        save(list)
    }

    func noteUsed(key: String) {
        var list = approvedClients
        guard let i = list.firstIndex(where: { $0.key == key }) else { return }
        // Coarse (per minute) so a busy AI does not rewrite defaults on every command.
        if let last = list[i].lastUsed, Date().timeIntervalSince(last) < 60 { return }
        list[i].lastUsed = Date()
        save(list, notify: false)
    }

    func revoke(key: String) {
        save(approvedClients.filter { $0.key != key })
    }

    func revokeAll() { save([]) }

    private func save(_ list: [ApprovedClient], notify: Bool = true) {
        if let data = try? JSONEncoder().encode(list) { defaults.set(data, forKey: Key.approved) }
        if notify { changed() }
    }

    private func changed() {
        NotificationCenter.default.post(name: AIGateStore.didChange, object: self)
    }
}
