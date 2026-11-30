import Darwin
import Foundation

/// Minimal HTTP/1.1 server for the AI gate on a user-only Unix socket and on 127.0.0.1. One request per
/// connection (Connection: close). Requests that a web page could make (any `Origin` / `Sec-Fetch-*` header,
/// a foreign `Host`, CORS preflights) are refused before routing, so websites cannot reach the gate.
final class AIGateServer {
    struct Request {
        let method: String
        let path: String
        let query: [String: String]
        let headers: [String: String]   // lowercased names
        let body: Data
        let peerPID: pid_t?             // known for Unix-socket peers
        let peerPort: UInt16?           // TCP peers: the client's port (pid resolved on demand)
    }

    struct Response {
        var status: Int
        var contentType: String = "text/plain; charset=utf-8"
        var body: Data

        static func text(_ s: String, status: Int = 200) -> Response {
            Response(status: status, body: Data((s.hasSuffix("\n") ? s : s + "\n").utf8))
        }
        static func json(_ obj: Any, status: Int = 200) -> Response {
            let data = (try? JSONSerialization.data(withJSONObject: obj, options: [.sortedKeys])) ?? Data("{}".utf8)
            return Response(status: status, contentType: "application/json", body: data + Data("\n".utf8))
        }
    }

    /// Called on the main queue; reply exactly once (from any queue).
    var handler: ((Request, @escaping (Response) -> Void) -> Void)?

    private(set) var tcpPort: UInt16 = 0
    private(set) var socketPath: String?
    private var listenFDs: [Int32] = []
    private var sources: [DispatchSourceRead] = []
    private let acceptQueue = DispatchQueue(label: "com.safarium.aigate.accept")
    private static let maxRequestBytes = 8 * 1024 * 1024

    deinit { stop() }

    /// Binds 127.0.0.1 on the first free port of `ports`.
    func startTCP(ports: ClosedRange<UInt16>) -> Bool {
        for port in ports {
            let fd = socket(AF_INET, SOCK_STREAM, 0)
            guard fd >= 0 else { continue }
            var one: Int32 = 1
            setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
            var addr = sockaddr_in()
            addr.sin_family = sa_family_t(AF_INET)
            addr.sin_port = port.bigEndian
            addr.sin_addr.s_addr = inet_addr("127.0.0.1")
            let bound = withUnsafePointer(to: &addr) {
                $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, socklen_t(MemoryLayout<sockaddr_in>.size)) }
            }
            if bound == 0 && listen(fd, 16) == 0 {
                tcpPort = port
                addListener(fd)
                return true
            }
            close(fd)
        }
        return false
    }

    /// Binds a Unix socket at `path` (mode 0600). Refuses to take over a socket another live process serves.
    func startUnix(path: String) -> Bool {
        if FileManager.default.fileExists(atPath: path) {
            if AIGateServer.unixSocketIsLive(path) { return false }
            unlink(path)
        }
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0 else { return false }
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        guard var addr = AIGateServer.unixAddress(path) else { close(fd); return false }
        let oldMask = umask(0o177)
        let bound = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { bind(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
        }
        umask(oldMask)
        guard bound == 0, listen(fd, 16) == 0 else { close(fd); return false }
        chmod(path, 0o600)
        socketPath = path
        addListener(fd)
        return true
    }

    func stop() {
        for s in sources { s.cancel() }
        sources.removeAll()
        listenFDs.removeAll()
        if let p = socketPath { unlink(p) }
        socketPath = nil
        tcpPort = 0
    }

    private func addListener(_ fd: Int32) {
        let flags = fcntl(fd, F_GETFL)
        _ = fcntl(fd, F_SETFL, flags | O_NONBLOCK)
        listenFDs.append(fd)
        let src = DispatchSource.makeReadSource(fileDescriptor: fd, queue: acceptQueue)
        src.setEventHandler { [weak self] in
            while true {
                let c = accept(fd, nil, nil)
                if c < 0 { break }
                self?.serve(c)
            }
        }
        src.setCancelHandler { close(fd) }
        src.resume()
        sources.append(src)
    }

    private func serve(_ fd: Int32) {
        let flags = fcntl(fd, F_GETFL)
        _ = fcntl(fd, F_SETFL, flags & ~O_NONBLOCK)
        var one: Int32 = 1
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, socklen_t(MemoryLayout<Int32>.size))
        var tv = timeval(tv_sec: 30, tv_usec: 0)
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, socklen_t(MemoryLayout<timeval>.size))
        DispatchQueue.global(qos: .userInitiated).async { [weak self] in
            guard let self else { close(fd); return }
            guard let req = self.readRequest(fd) else {
                self.write(fd, .text("bad request", status: 400))
                return
            }
            if let refusal = AIGateServer.refusalForUntrustedOrigin(req, tcpPort: self.tcpPort) {
                self.write(fd, refusal)
                return
            }
            DispatchQueue.main.async {
                guard let handler = self.handler else { self.write(fd, .text("gate offline", status: 503)); return }
                var replied = false
                handler(req) { resp in
                    guard !replied else { return }
                    replied = true
                    DispatchQueue.global(qos: .userInitiated).async { self.write(fd, resp) }
                }
            }
        }
    }

    /// Web pages can reach 127.0.0.1 too; they always send Origin / Sec-Fetch-* and cannot forge Host.
    static func refusalForUntrustedOrigin(_ req: Request, tcpPort: UInt16) -> Response? {
        if req.method == "OPTIONS" { return .text("forbidden", status: 403) }
        for h in ["origin", "sec-fetch-site", "sec-fetch-mode", "sec-fetch-dest", "referer"] where req.headers[h] != nil {
            return .text("browser-originated requests are not accepted", status: 403)
        }
        // A page cannot add custom headers without a CORS preflight (refused above): `<img>`/form requests stop here.
        if req.path.hasPrefix("/v1/") && req.headers["x-safarium-ai"] == nil {
            return .text("missing X-Safarium-AI header (see GET /)", status: 400)
        }
        if req.peerPID == nil {  // TCP: anti DNS-rebinding
            let host = (req.headers["host"] ?? "").lowercased()
            let ok = ["127.0.0.1:\(tcpPort)", "localhost:\(tcpPort)", "[::1]:\(tcpPort)"]
            if !ok.contains(host) { return .text("bad host", status: 403) }
        }
        return nil
    }

    private func readRequest(_ fd: Int32) -> Request? {
        var buf = Data()
        var chunk = [UInt8](repeating: 0, count: 65536)
        var headerEnd: Range<Data.Index>?
        let sep = Data("\r\n\r\n".utf8)
        while headerEnd == nil {
            let n = recv(fd, &chunk, chunk.count, 0)
            if n <= 0 { return nil }
            buf.append(chunk, count: n)
            if buf.count > AIGateServer.maxRequestBytes { return nil }
            headerEnd = buf.range(of: sep)
        }
        guard let he = headerEnd,
              let head = String(data: buf[buf.startIndex..<he.lowerBound], encoding: .utf8) else { return nil }
        var lines = head.components(separatedBy: "\r\n")
        let requestLine = lines.removeFirst().split(separator: " ")
        guard requestLine.count >= 2 else { return nil }
        var headers: [String: String] = [:]
        for l in lines {
            guard let c = l.firstIndex(of: ":") else { continue }
            headers[l[..<c].trimmingCharacters(in: .whitespaces).lowercased()] = l[l.index(after: c)...].trimmingCharacters(in: .whitespaces)
        }
        let length = Int(headers["content-length"] ?? "0") ?? 0
        guard length >= 0, length <= AIGateServer.maxRequestBytes else { return nil }
        var body = buf[he.upperBound...]
        while body.count < length {
            let n = recv(fd, &chunk, chunk.count, 0)
            if n <= 0 { return nil }
            body.append(contentsOf: chunk[0..<n])
        }
        let target = String(requestLine[1])
        var comps = URLComponents(string: "http://gate" + (target.hasPrefix("/") ? target : "/" + target))
        if comps == nil { comps = URLComponents(string: "http://gate/") }
        var query: [String: String] = [:]
        // Form encoding: '+' is a space (curl --data-urlencode, HTML forms).
        for item in comps?.percentEncodedQueryItems ?? [] {
            let dec = { (s: String) in s.replacingOccurrences(of: "+", with: " ").removingPercentEncoding ?? s }
            query[dec(item.name)] = dec(item.value ?? "")
        }
        var peerPID: pid_t?
        var peerPort: UInt16?
        var ss = sockaddr_storage()
        var len = socklen_t(MemoryLayout<sockaddr_storage>.size)
        let gotPeer = withUnsafeMutablePointer(to: &ss) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { getpeername(fd, $0, &len) }
        }
        if gotPeer == 0 && ss.ss_family == sa_family_t(AF_UNIX) {
            var pid: pid_t = 0
            var plen = socklen_t(MemoryLayout<pid_t>.size)
            if getsockopt(fd, 0 /* SOL_LOCAL */, 0x002 /* LOCAL_PEERPID */, &pid, &plen) == 0 { peerPID = pid }
        } else if gotPeer == 0 && ss.ss_family == sa_family_t(AF_INET) {
            peerPort = withUnsafePointer(to: &ss) {
                $0.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { UInt16(bigEndian: $0.pointee.sin_port) }
            }
        }
        return Request(method: String(requestLine[0]).uppercased(), path: comps?.path ?? "/", query: query,
                       headers: headers, body: Data(body.prefix(length)), peerPID: peerPID, peerPort: peerPort)
    }

    private func write(_ fd: Int32, _ resp: Response) {
        let reason: String
        switch resp.status {
        case 200: reason = "OK"
        case 400: reason = "Bad Request"
        case 401: reason = "Unauthorized"
        case 403: reason = "Forbidden"
        case 404: reason = "Not Found"
        case 408: reason = "Request Timeout"
        case 409: reason = "Conflict"
        case 503: reason = "Service Unavailable"
        default: reason = "Error"
        }
        var out = Data("HTTP/1.1 \(resp.status) \(reason)\r\nContent-Type: \(resp.contentType)\r\nContent-Length: \(resp.body.count)\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n".utf8)
        out.append(resp.body)
        out.withUnsafeBytes { raw in
            var off = 0
            while off < raw.count {
                let n = send(fd, raw.baseAddress!.advanced(by: off), raw.count - off, 0)
                if n <= 0 { break }
                off += n
            }
        }
        close(fd)
    }

    static func unixAddress(_ path: String) -> sockaddr_un? {
        var addr = sockaddr_un()
        addr.sun_family = sa_family_t(AF_UNIX)
        let bytes = Array(path.utf8)
        let cap = MemoryLayout.size(ofValue: addr.sun_path)
        guard bytes.count < cap else { return nil }
        withUnsafeMutableBytes(of: &addr.sun_path) { raw in
            for (i, b) in bytes.enumerated() { raw[i] = b }
            raw[bytes.count] = 0
        }
        return addr
    }

    static func unixSocketIsLive(_ path: String) -> Bool {
        let fd = socket(AF_UNIX, SOCK_STREAM, 0)
        guard fd >= 0, var addr = unixAddress(path) else { return false }
        defer { close(fd) }
        let r = withUnsafePointer(to: &addr) {
            $0.withMemoryRebound(to: sockaddr.self, capacity: 1) { connect(fd, $0, socklen_t(MemoryLayout<sockaddr_un>.size)) }
        }
        return r == 0
    }
}

/// Who is on the other end of a connection: the process, and the app it runs under (Terminal, Claude, Cursor…).
struct AIGatePeerProcess {
    let pid: pid_t
    let executable: String
    let app: String

    /// Shells and transfer tools between the AI and the socket; the AI is the first ancestor that is not one.
    private static let helpers: Set<String> = ["curl", "bash", "sh", "zsh", "dash", "fish", "env", "timeout", "xargs",
                                               "safarium-ai", "python3", "Python", "nc", "socat", "login", "sudo"]

    static func resolve(pid: pid_t) -> AIGatePeerProcess? {
        guard pid > 0, var exe = executablePath(pid) else { return nil }
        var probe = pid
        for _ in 0..<8 {
            guard helpers.contains((exe as NSString).lastPathComponent) else { break }
            let p = parentPID(probe)
            guard p > 1, let pe = executablePath(p), !pe.contains(".app/Contents/MacOS/Terminal"), !pe.hasSuffix("/iTerm2") else { break }
            probe = p
            exe = pe
        }
        var app = ""
        var cur = pid
        for _ in 0..<12 {
            guard let path = executablePath(cur) else { break }
            if let r = path.range(of: ".app/") {
                app = URL(fileURLWithPath: String(path[..<r.lowerBound]) + ".app").deletingPathExtension().lastPathComponent
                break
            }
            let p = parentPID(cur)
            if p <= 1 { break }
            cur = p
        }
        return AIGatePeerProcess(pid: pid, executable: exe, app: app)
    }

    /// TCP clients: the process that owns the connection's client port (lsof; only used when an AI connects).
    static func pidOwningLocalTCPPort(_ port: UInt16) -> pid_t? {
        let p = Process()
        p.executableURL = URL(fileURLWithPath: "/usr/sbin/lsof")
        p.arguments = ["-nP", "-iTCP@127.0.0.1:\(port)", "-sTCP:ESTABLISHED", "-Fpn"]
        let pipe = Pipe()
        p.standardOutput = pipe
        p.standardError = FileHandle.nullDevice
        do { try p.run() } catch { return nil }
        let data = pipe.fileHandleForReading.readDataToEndOfFile()
        p.waitUntilExit()
        let me = getpid()
        var current: pid_t?
        for line in String(decoding: data, as: UTF8.self).split(separator: "\n") {
            if line.hasPrefix("p") { current = pid_t(line.dropFirst()) ; continue }
            // The client's own row names its local port first: n127.0.0.1:<port>->127.0.0.1:<gate>
            if line.hasPrefix("n"), let c = current, c != me, line.contains(":\(port)->") { return c }
        }
        return nil
    }

    static func executablePath(_ pid: pid_t) -> String? {
        var buf = [CChar](repeating: 0, count: 4096)
        let n = proc_pidpath(pid, &buf, UInt32(buf.count))
        return n > 0 ? String(cString: buf) : nil
    }

    static func parentPID(_ pid: pid_t) -> pid_t {
        var info = kinfo_proc()
        var size = MemoryLayout<kinfo_proc>.stride
        var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
        guard sysctl(&mib, 4, &info, &size, nil, 0) == 0, size > 0 else { return 0 }
        return info.kp_eproc.e_ppid
    }
}
