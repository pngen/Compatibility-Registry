#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include "compat/net.hpp"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <sstream>
#include <thread>

#pragma comment(lib, "ws2_32.lib")

namespace compat {

static std::once_flag g_wsa;
static void init_wsa() {
    std::call_once(g_wsa, []() {
        WSADATA d; WSAStartup(MAKEWORD(2, 2), &d);
    });
}

static std::uint32_t crc32_js(const std::uint8_t* data, std::size_t n) {
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < n; ++i) {
        c ^= static_cast<std::uint32_t>(data[i]);
        for (int b = 0; b < 8; ++b) {
            if (c & 1u) c = (c >> 1) ^ 0xEDB88320u;
            else c >>= 1;
        }
    }
    return c ^ 0xFFFFFFFFu;
}

static void w_u8(std::vector<std::uint8_t>& o, std::uint8_t v) { o.push_back(v); }
static void w_u32be(std::vector<std::uint8_t>& o, std::uint32_t v) {
    o.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFFu));
    o.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFFu));
    o.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFFu));
    o.push_back(static_cast<std::uint8_t>(v & 0xFFu));
}

// Both sides refuse a longer payload, so it must not be sent either.
static constexpr std::size_t kMaxPayload = 64u * 1024u * 1024u;

std::vector<std::uint8_t> frame_message(MsgType type, const Canon& payload) {
    std::vector<std::uint8_t> pl = canonical_encode(payload);
    if (pl.size() > kMaxPayload) throw std::runtime_error("message exceeds the frame limit");
    std::vector<std::uint8_t> out;
    out.reserve(10 + pl.size() + 4);
    w_u32be(out, 0x43524E57u);           // "CRNW"
    w_u8(out, 1);                        // protocol version
    w_u8(out, static_cast<std::uint8_t>(type));
    w_u32be(out, static_cast<std::uint32_t>(pl.size()));
    out.insert(out.end(), pl.begin(), pl.end());
    std::uint32_t crc = crc32_js(pl.data(), pl.size());
    w_u32be(out, crc);
    return out;
}

struct BufReader {
    const std::uint8_t* d; std::size_t n; std::size_t p = 0;
    std::uint8_t u8() { if (p >= n) throw std::runtime_error("unframe: short (u8)"); return d[p++]; }
    std::uint32_t u32be() {
        if (n - p < 4) throw std::runtime_error("unframe: short (u32)");
        std::uint32_t v = (static_cast<std::uint32_t>(d[p]) << 24) | (static_cast<std::uint32_t>(d[p+1]) << 16) |
                          (static_cast<std::uint32_t>(d[p+2]) << 8) | static_cast<std::uint32_t>(d[p+3]);
        p += 4; return v;
    }
};

NetMessage unframe_message(std::span<const std::uint8_t> bytes, std::size_t& consumed) {
    if (bytes.size() < 10) throw std::runtime_error("unframe: header too short");
    BufReader r{ bytes.data(), bytes.size(), 0 };
    std::uint32_t magic = r.u32be();
    if (magic != 0x43524E57u) throw std::runtime_error("unframe: bad magic");
    std::uint8_t ver = r.u8();
    if (ver != 1) throw std::runtime_error("unframe: bad version");
    std::uint8_t type = r.u8();
    std::uint32_t len = r.u32be();
    if (len > bytes.size() - 10) throw std::runtime_error("unframe: length exceeds buffer");
    if (bytes.size() - 10 - len < 4) throw std::runtime_error("unframe: missing checksum");
    const std::uint8_t* pl = bytes.data() + 10;
    std::uint32_t stored = (static_cast<std::uint32_t>(bytes[10 + len]) << 24) |
                           (static_cast<std::uint32_t>(bytes[10 + len + 1]) << 16) |
                           (static_cast<std::uint32_t>(bytes[10 + len + 2]) << 8) |
                           static_cast<std::uint32_t>(bytes[10 + len + 3]);
    std::uint32_t calc = crc32_js(pl, len);
    if (calc != stored) throw std::runtime_error("unframe: checksum mismatch");
    NetMessage m;
    m.type = static_cast<MsgType>(type);
    m.payload = canonical_decode(std::span<const std::uint8_t>(pl, len));
    consumed = 10 + len + 4;
    return m;
}

std::size_t NetMessage::field_uuid(std::uint32_t tag, Uuid& out) const {
    const Canon* v = payload.field(tag);
    if (!v || v->kind() != CanonKind::Uuid) return 0;
    out = v->as_uuid(); return 1;
}
std::string NetMessage::field_str(std::uint32_t tag) const {
    const Canon* v = payload.field(tag);
    if (!v || v->kind() != CanonKind::Str) return {};
    return v->as_string();
}

// ---------------------------------------------------------------------------
// Socket helpers
// ---------------------------------------------------------------------------
static bool sock_send_all(std::uint64_t s, const std::uint8_t* d, std::size_t n) {
    std::size_t off = 0;
    while (off < n) {
        int sent = ::send(static_cast<SOCKET>(s), reinterpret_cast<const char*>(d + off), static_cast<int>(n - off), 0);
        if (sent <= 0) return false;
        off += static_cast<std::size_t>(sent);
    }
    return true;
}
static bool sock_recv_exact(std::uint64_t s, std::uint8_t* d, std::size_t n) {
    std::size_t off = 0;
    while (off < n) {
        int got = ::recv(static_cast<SOCKET>(s), reinterpret_cast<char*>(d + off), static_cast<int>(n - off), 0);
        if (got <= 0) return false;
        off += static_cast<std::size_t>(got);
    }
    return true;
}
static bool recv_frame(std::uint64_t s, NetMessage& out, std::string& err) {
    std::array<std::uint8_t, 10> hdr{};
    if (!sock_recv_exact(s, hdr.data(), 10)) { err = "recv header failed"; return false; }
    std::size_t len = (static_cast<std::size_t>(hdr[6]) << 24) | (static_cast<std::size_t>(hdr[7]) << 16) |
                      (static_cast<std::size_t>(hdr[8]) << 8) | static_cast<std::size_t>(hdr[9]);
    if (len > kMaxPayload) { err = "frame too large"; return false; }
    std::vector<std::uint8_t> frame(10 + len + 4);
    std::memcpy(frame.data(), hdr.data(), 10);
    if (!sock_recv_exact(s, frame.data() + 10, len + 4)) { err = "recv body failed"; return false; }
    std::size_t consumed = 0;
    try { out = unframe_message(frame, consumed); } catch (const std::exception& e) { err = e.what(); return false; }
    return true;
}

static Canon enc_constraint_wire(const Constraint& c) {
    Canon::Record r = Canon::rec();
    Canon::put_uint(r, 1, static_cast<std::uint64_t>(c.op));
    Canon::put_str(r, 2, c.field);
    Canon::put_str(r, 3, c.right_field);
    Canon::put(r, 4, c.expected);
    Canon::put(r, 5, c.expected2);
    Canon::put_seq(r, 6, c.set);
    Canon::put_str(r, 7, c.note);
    return Canon::mk_record(std::move(r));
}
static Canon enc_constraints_wire(const std::vector<Constraint>& list) {
    Canon::Seq s;
    for (const auto& c : list) s.push_back(enc_constraint_wire(c));
    return Canon::mk_seq(std::move(s));
}
// Returns false for a constraint whose predicate is not a known PredOp.
static bool dec_constraint_wire(const Canon& c, Constraint& x) {
    if (c.kind() != CanonKind::Record) return false;
    const Canon* v = c.field(1);
    if (v && v->kind()==CanonKind::Uint) {
        if (v->as_uint() > static_cast<std::uint64_t>(PredOp::Truthy)) return false;
        x.op = static_cast<PredOp>(v->as_uint());
    }
    v = c.field(2); if (v && v->kind()==CanonKind::Str) x.field = v->as_string();
    v = c.field(3); if (v && v->kind()==CanonKind::Str) x.right_field = v->as_string();
    v = c.field(4); if (v) x.expected = *v;
    v = c.field(5); if (v) x.expected2 = *v;
    v = c.field(6); if (v && v->kind()==CanonKind::Sequence) x.set = v->as_seq();
    v = c.field(7); if (v && v->kind()==CanonKind::Str) x.note = v->as_string();
    return true;
}
// Reads a list of constraints. A list that cannot be read must not become an
// empty one: a rule without constraints applies to everything.
static bool dec_constraints_wire(const Canon& payload, std::uint32_t tag, bool required, std::vector<Constraint>& out) {
    const Canon* v = payload.field(tag);
    if (!v) return !required;
    if (v->kind() != CanonKind::Sequence) return false;
    for (const auto& e : v->as_seq()) {
        Constraint c;
        if (!dec_constraint_wire(e, c)) return false;
        out.push_back(std::move(c));
    }
    return true;
}

// Fills a decision from the coordinator's answer. Returns false for an answer
// that does not state an outcome: that must not read as the first enumerator, EXACT.
static bool dec_decision_wire(const NetMessage& resp, CompatibilityDecision& dec, std::string& err) {
    const Canon* v = resp.payload.field(1);
    if (resp.type != MsgType::Decision || !v || v->kind() != CanonKind::Uint || v->as_uint() > static_cast<std::uint64_t>(Outcome::InsufficientEvidence)) {
        err = "malformed decision";
        return false;
    }
    dec.outcome = static_cast<Outcome>(v->as_uint());
    resp.field_uuid(2, dec.decision_id);
    resp.field_uuid(3, dec.rule_id);
    dec.explanation = resp.field_str(4);
    v = resp.payload.field(5); if (v && v->kind()==CanonKind::Uint) dec.rule_generation.value = v->as_uint();
    v = resp.payload.field(6); if (v && v->kind()==CanonKind::Uint) dec.registry_generation.value = v->as_uint();
    auto strings = [&](std::uint32_t tag, std::vector<std::string>& out) {
        const Canon* s = resp.payload.field(tag);
        out.clear();
        if (s && s->kind()==CanonKind::Sequence) for (const auto& e : s->as_seq()) if (e.kind()==CanonKind::Str) out.push_back(e.as_string());
    };
    strings(7, dec.adaptations);
    strings(8, dec.missing_evidence);
    v = resp.payload.field(9);
    if (v && v->kind()==CanonKind::Bytes && v->as_string().size() == dec.digest.size()) std::memcpy(dec.digest.data(), v->as_string().data(), dec.digest.size());
    return true;
}

// ---------------------------------------------------------------------------
// Client
// ---------------------------------------------------------------------------
RegistryClient::RegistryClient(std::uint16_t port) : port_(port) {}
RegistryClient::~RegistryClient() { close(); }

bool RegistryClient::connect(std::string& err) {
    init_wsa();
    close();
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { err = "socket failed"; return false; }
    sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(port_);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        err = "connect failed"; ::closesocket(s); return false;
    }
    socket_ = static_cast<std::uint64_t>(s);
    connected_ = true;
    return true;
}
void RegistryClient::close() {
    if (connected_ && socket_) { ::closesocket(static_cast<SOCKET>(socket_)); }
    socket_ = 0; connected_ = false;
}

bool RegistryClient::send(MsgType type, const Canon& payload, NetMessage& response, std::string& err) {
    if (!connected_) { err = "not connected"; return false; }
    std::vector<std::uint8_t> frame;
    try { frame = frame_message(type, payload); } catch (const std::exception& e) { err = e.what(); return false; }
    // After a failure the stream may still hold the rest of this exchange, which
    // the next request would take for its own answer: the connection is finished.
    if (!sock_send_all(socket_, frame.data(), frame.size())) { err = "send failed"; close(); return false; }
    NetMessage resp;
    if (!recv_frame(socket_, resp, err)) { close(); return false; }
    if (resp.type == MsgType::Error) { err = resp.field_str(1); return false; }
    if (resp.type != MsgType::Ack && resp.type != MsgType::Decision) { err = "unexpected response"; return false; }
    response = std::move(resp);
    return true;
}

bool RegistryClient::register_source(const std::string& source, const std::string& scope, Uuid& boot_id, std::string& err) {
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, source);
    Canon::put_str(r, 2, scope);
    NetMessage resp;
    if (!send(MsgType::RegisterSource, Canon::mk_record(std::move(r)), resp, err)) return false;
    std::uint64_t epoch2 = 0;
    const Canon* ev = resp.payload.field(2);
    if (ev && ev->kind()==CanonKind::Uint) epoch2 = ev->as_uint();
    epoch_ = epoch2;
    const Canon* gv = resp.payload.field(3);
    source_generation_ = gv && gv->kind()==CanonKind::Uint ? gv->as_uint() : 1;
    if (!resp.field_uuid(1, boot_id)) { err = "malformed registration answer"; return false; }
    return true;
}

bool RegistryClient::register_profile(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                                      const Canon& profile, ProfileKind kind, const std::string& domain,
                                      Uuid& profile_id, std::string& err) {
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, source);
    Canon::put_uuid(r, 2, boot_id);
    Canon::put_uint(r, 3, source_gen);
    Canon::put_str(r, 4, domain);
    Canon::put_record(r, 5, profile.as_record());
    Canon::put_uint(r, 6, static_cast<std::uint64_t>(kind));
    Canon::put_uint(r, 100u, epoch_);
    NetMessage resp;
    if (!send(MsgType::RegisterProfile, Canon::mk_record(std::move(r)), resp, err)) return false;
    if (!resp.field_uuid(1, profile_id)) { err = "malformed profile answer"; return false; }
    return true;
}

bool RegistryClient::register_rule(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                                   const CompatibilityRule& rule, std::string& err) {
    // The complete rule: one that arrives without a clause, or without its kind,
    // would allow what the source forbids. The coordinator assigns the generation.
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, source); Canon::put_uuid(r, 2, boot_id); Canon::put_uint(r, 3, source_gen);
    Canon::put_uuid(r, 4, rule.rule_id.value);
    Canon::put_uint(r, 5, rule.generation.value);
    Canon::put_str(r, 6, rule.scope);
    Canon::put_str(r, 7, rule.domain);
    Canon::put_int(r, 8, rule.priority);
    Canon::put_uint(r, 9, static_cast<std::uint64_t>(rule.outcome));
    Canon::put(r, 10, enc_constraints_wire(rule.required));
    Canon::put(r, 11, enc_constraints_wire(rule.incompatible_with));
    if (rule.left_kind) Canon::put_uint(r, 12, static_cast<std::uint64_t>(*rule.left_kind));
    if (rule.right_kind) Canon::put_uint(r, 13, static_cast<std::uint64_t>(*rule.right_kind));
    Canon::put_uint(r, 14, static_cast<std::uint64_t>(rule.kind));
    Canon::put(r, 15, enc_constraints_wire(rule.any_of));
    Canon::put(r, 16, enc_constraints_wire(rule.conditions));
    { Canon::Seq s; for (const auto& a : rule.adaptations) s.push_back(Canon::mk_str(a)); Canon::put_seq(r, 17, std::move(s)); }
    Canon::put_str(r, 18, rule.provenance);
    Canon::put_bool(r, 19, rule.active);
    Canon::put_uint(r, 100u, epoch_);
    NetMessage resp;
    if (!send(MsgType::RegisterRule, Canon::mk_record(std::move(r)), resp, err)) return false;
    return true;
}

bool RegistryClient::register_evidence(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                                       const EvidenceRecord& ev, std::string& err) {
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, source); Canon::put_uuid(r, 2, boot_id); Canon::put_uint(r, 3, source_gen);
    Canon::put_str(r, 4, ev.field);
    Canon::put(r, 5, ev.value);   // any kind (as_record() dropped scalar values)
    Canon::put_uuid(r, 6, ev.subject);
    Canon::put_str(r, 7, ev.provenance);
    Canon::put_str(r, 8, ev.observed_timestamp);
    Canon::put_uint(r, 9, static_cast<std::uint64_t>(ev.kind));
    Canon::put_bool(r, 10, ev.validated);
    Canon::put_str(r, 11, ev.digest_hex);
    Canon::put_uuid(r, 12, ev.id.value);
    Canon::put_uint(r, 100u, epoch_);
    NetMessage resp;
    if (!send(MsgType::RegisterEvidence, Canon::mk_record(std::move(r)), resp, err)) return false;
    return true;
}

bool RegistryClient::query_pair(const Uuid& left, const Uuid& right, CompatibilityDecision& dec, std::string& err) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, left); Canon::put_uuid(r, 2, right);
    Canon::put_uint(r, 100u, epoch_);
    NetMessage resp;
    if (!send(MsgType::QueryPair, Canon::mk_record(std::move(r)), resp, err)) return false;
    dec.left = left; dec.right = right;
    return dec_decision_wire(resp, dec, err);
}

bool RegistryClient::query_requirement(const Uuid& candidate, const Uuid& requirement, CompatibilityDecision& dec, std::string& err) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, candidate); Canon::put_uuid(r, 2, requirement);
    Canon::put_uint(r, 100u, epoch_);
    NetMessage resp;
    if (!send(MsgType::QueryRequirement, Canon::mk_record(std::move(r)), resp, err)) return false;
    dec.left = candidate; dec.right = requirement;
    return dec_decision_wire(resp, dec, err);
}

bool RegistryClient::invalidate(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                                const Uuid& target, const std::string& reason, std::string& err) {
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, source); Canon::put_uuid(r, 2, boot_id); Canon::put_uint(r, 3, source_gen);
    Canon::put_uuid(r, 4, target); Canon::put_str(r, 5, reason);
    Canon::put_uint(r, 100u, epoch_);
    NetMessage resp;
    if (!send(MsgType::Invalidate, Canon::mk_record(std::move(r)), resp, err)) return false;
    return true;
}

bool RegistryClient::snapshot(std::string& err) {
    Canon::Record r = Canon::rec();
    NetMessage resp;
    if (!send(MsgType::Snapshot, Canon::mk_record(std::move(r)), resp, err)) return false;
    return true;
}

bool RegistryClient::shutdown(std::string& err) {
    Canon::Record r = Canon::rec();
    NetMessage resp;
    return send(MsgType::Shutdown, Canon::mk_record(std::move(r)), resp, err);
}

namespace {
static Canon err_rec(const std::string& m) { Canon::Record r = Canon::rec(); Canon::put_str(r, 1, m); return Canon::mk_record(std::move(r)); }
static Canon ack_rec() { return Canon::mk_record(Canon::rec()); }
static Canon enc_decision_wire(const CompatibilityDecision& d) {
    Canon::Record r = Canon::rec();
    Canon::put_uint(r, 1, static_cast<std::uint64_t>(d.outcome));
    Canon::put_uuid(r, 2, d.decision_id);
    Canon::put_uuid(r, 3, d.rule_id);
    Canon::put_str(r, 4, d.explanation);
    Canon::put_uint(r, 5, d.rule_generation.value);
    Canon::put_uint(r, 6, d.registry_generation.value);
    { Canon::Seq s; for (const auto& a : d.adaptations) s.push_back(Canon::mk_str(a)); Canon::put_seq(r, 7, std::move(s)); }
    { Canon::Seq s; for (const auto& m : d.missing_evidence) s.push_back(Canon::mk_str(m)); Canon::put_seq(r, 8, std::move(s)); }
    Canon::put_bytes(r, 9, std::string(reinterpret_cast<const char*>(d.digest.data()), d.digest.size()));
    return Canon::mk_record(std::move(r));
}
static constexpr std::uint32_t kEpochTag = 100;

// A scope that is the name of a profile kind limits its source to that kind,
// whatever domain the source writes into a request. Any other scope is a label
// of the sources' own and is compared with the domain only.
static bool scope_allows_any_kind(const std::string& scope) {
    for (std::uint8_t k = 0; k <= static_cast<std::uint8_t>(ProfileKind::CapabilitySet); ++k) {
        if (scope == profile_kind_name(static_cast<ProfileKind>(k))) return false;
    }
    return true;
}
static bool scope_allows_kind(const std::string& scope, ProfileKind kind) {
    return scope_allows_any_kind(scope) || scope == profile_kind_name(kind);
}
} // namespace

CoordinatorServer::CoordinatorServer(std::uint16_t port) : port_(port) {}
CoordinatorServer::CoordinatorServer(std::uint16_t port, std::unique_ptr<CompatibilityRegistry> seed) : port_(port) {
    if (seed) registry_ = std::move(seed);
}
CoordinatorServer::~CoordinatorServer() {
    stop();
    close_listener();
}

bool CoordinatorServer::start(std::string& err) {
    init_wsa();
    std::lock_guard<std::mutex> lk(net_mtx_);
    if (stopping_) { err = "coordinator is stopped"; return false; }
    if (socket_) return true;
    SOCKET ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ls == INVALID_SOCKET) { err = "socket failed"; return false; }
    // The protocol has no authentication and its client connects to this host
    // only; the port belongs to this process alone.
    BOOL exclusive = TRUE;
    ::setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
    sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port_); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int alen = sizeof(a);
    u_long nonblocking = 1;
    if (::bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == SOCKET_ERROR || ::listen(ls, SOMAXCONN) == SOCKET_ERROR ||
        ::getsockname(ls, reinterpret_cast<sockaddr*>(&a), &alen) == SOCKET_ERROR || ::ioctlsocket(ls, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        err = "cannot listen on port " + std::to_string(port_) + " (error " + std::to_string(::WSAGetLastError()) + ")";
        ::closesocket(ls);
        return false;
    }
    port_ = ntohs(a.sin_port);
    socket_ = static_cast<std::uint64_t>(ls);
    return true;
}

void CoordinatorServer::close_listener() {
    std::lock_guard<std::mutex> lk(net_mtx_);
    if (socket_) ::closesocket(static_cast<SOCKET>(socket_));
    socket_ = 0;
}

void CoordinatorServer::run() {
    std::string err;
    if (!start(err)) return;
    const SOCKET ls = static_cast<SOCKET>(socket_);   // closed by this thread only, once it is done
    bool done = false;
    while (!done && !stopping_) {
        fd_set rd; FD_ZERO(&rd); FD_SET(ls, &rd);
        timeval tick{0, 50 * 1000};   // how soon stop() is noticed while nobody connects
        if (::select(0, &rd, nullptr, nullptr, &tick) == SOCKET_ERROR) { ::Sleep(10); continue; }
        if (!FD_ISSET(ls, &rd)) continue;
        SOCKET cs = ::accept(ls, nullptr, nullptr);
        if (cs == INVALID_SOCKET) continue;   // the peer gave up in between
        u_long blocking = 0;
        ::ioctlsocket(cs, FIONBIO, &blocking);
        { std::lock_guard<std::mutex> lk(net_mtx_); client_ = static_cast<std::uint64_t>(cs); }
        // Serve one connection at a time. A "source" is identified by name inside
        // each request, so a single connection may carry many logical sources.
        // Network I/O never happens under the registry lock.
        while (!done && !stopping_) {
            NetMessage msg; std::string rerr;
            if (!recv_frame(static_cast<std::uint64_t>(cs), msg, rerr)) break;
            // A request that throws, or whose answer does not fit into a frame, is
            // answered with an error frame; it must not terminate the coordinator.
            std::vector<std::uint8_t> frame;
            try {
                NetMessage resp;
                if (handle_request(msg, resp)) frame = frame_message(resp.type, resp.payload);
                else frame = frame_message(MsgType::Error, resp.payload.field(1) ? resp.payload : err_rec("request failed"));
            } catch (const std::exception& e) { frame = frame_message(MsgType::Error, err_rec(std::string("request failed: ") + e.what())); }
            if (!sock_send_all(static_cast<std::uint64_t>(cs), frame.data(), frame.size())) break;
            if (msg.type == MsgType::Shutdown) done = true;
        }
        std::lock_guard<std::mutex> lk(net_mtx_);
        client_ = 0;
        ::closesocket(cs);
    }
    close_listener();
}

// Ends run() from another thread, also while it waits for a connected peer.
void CoordinatorServer::stop() {
    stopping_ = true;
    std::lock_guard<std::mutex> lk(net_mtx_);
    if (!client_) return;
    ::shutdown(static_cast<SOCKET>(client_), SD_BOTH);
    ::CancelIoEx(reinterpret_cast<HANDLE>(static_cast<SOCKET>(client_)), nullptr);
}

// Whether a source limited to `scope` may act on this profile. Caller holds mtx_.
bool CoordinatorServer::scope_covers_profile(const std::string& scope, const Uuid& id, bool if_unknown) const {
    const std::vector<ProfileRecord> hist = registry_->history_of(id);
    if (hist.empty()) return if_unknown;
    auto it = profile_domains_.find(id);
    // A recovered profile has no recorded domain; its kind names one.
    return (it != profile_domains_.end() ? it->second : std::string(profile_kind_name(hist.back().kind))) == scope;
}

bool CoordinatorServer::handle_request(const NetMessage& msg, NetMessage& response) {
    response.type = MsgType::Ack;
    switch (msg.type) {
        case MsgType::RegisterSource: {
            std::string source = msg.field_str(1);
            std::string scope = msg.field_str(2);
            if (source.empty()) { response.payload = err_rec("missing source name"); return false; }
            Uuid boot = Uuid::genseed();
            // A restarted source continues its generations: what it published last
            // stays the floor, also when only the recovered registry remembers it.
            std::uint64_t floor = std::max<std::uint64_t>(1, registry_->source_generation(source).value);
            { std::lock_guard<std::mutex> lk(mtx_);
              auto it = sources_.find(source);
              if (it != sources_.end()) floor = std::max(floor, it->second.generation);
              sources_[source] = SourceInfo{boot, floor, scope}; }
            Canon::Record r = Canon::rec();
            Canon::put_uuid(r, 1, boot);
            Canon::put_uint(r, 2, epoch_);
            Canon::put_uint(r, 3, floor);
            response.payload = Canon::mk_record(std::move(r));
            return true;
        }
        case MsgType::RegisterProfile: {
            std::string source = msg.field_str(1);
            Uuid boot; msg.field_uuid(2, boot);
            std::uint64_t sgen = 0; const Canon* v = msg.payload.field(3);
            if (v && v->kind()==CanonKind::Uint) sgen = v->as_uint();
            std::string domain = msg.field_str(4);
            const Canon* prof = msg.payload.field(5);
            const Canon* kindv = msg.payload.field(6);
            std::uint64_t epoch = 0; const Canon* ev = msg.payload.field(kEpochTag);
            if (ev && ev->kind()==CanonKind::Uint) epoch = ev->as_uint();
            if (!prof || prof->kind()!=CanonKind::Record || !kindv || kindv->kind()!=CanonKind::Uint) { response.payload = err_rec("bad profile"); return false; }
            if (kindv->as_uint() > static_cast<std::uint64_t>(ProfileKind::CapabilitySet)) { response.payload = err_rec("bad profile kind"); return false; }
            ProfileKind kind = static_cast<ProfileKind>(kindv->as_uint());
            { std::lock_guard<std::mutex> lk(mtx_);
              if (epoch != epoch_) { response.payload = err_rec("stale coordinator epoch"); return false; }
              auto it = sources_.find(source);
              if (it == sources_.end()) { response.payload = err_rec("unknown source"); return false; }
              if (it->second.boot_id != boot) { response.payload = err_rec("stale SourceBootId"); return false; }
              if (sgen < it->second.generation) { response.payload = err_rec("stale source generation"); return false; }
              if (it->second.scope != "*" && (it->second.scope != domain || !scope_allows_kind(domain, kind))) { response.payload = err_rec("source not authorized for domain"); return false; }
            }
            ProfileId pid = registry_->register_profile(kind, *prof, {}, "");
            { std::lock_guard<std::mutex> lk(mtx_); auto it = sources_.find(source); if (it != sources_.end()) it->second.generation = sgen; profile_domains_[pid.value] = domain; }
            Canon::Record r = Canon::rec(); Canon::put_uuid(r, 1, pid.value); response.payload = Canon::mk_record(std::move(r));
            return true;
        }
        case MsgType::RegisterRule: {
            std::string source = msg.field_str(1);
            Uuid boot; msg.field_uuid(2, boot);
            std::uint64_t sgen = 0; const Canon* sv = msg.payload.field(3);
            if (sv && sv->kind()==CanonKind::Uint) sgen = sv->as_uint();
            Uuid rid; msg.field_uuid(4, rid);
            std::uint64_t epoch = 0; const Canon* ev = msg.payload.field(kEpochTag);
            if (ev && ev->kind()==CanonKind::Uint) epoch = ev->as_uint();
            CompatibilityRule rule; rule.rule_id = CompatibilityRuleId(rid);
            rule.scope = msg.field_str(6); rule.domain = msg.field_str(7);
            const Canon* pv = msg.payload.field(8);
            if (!pv || pv->kind()!=CanonKind::Int || pv->as_int() < std::numeric_limits<int>::min() || pv->as_int() > std::numeric_limits<int>::max()) { response.payload = err_rec("bad rule priority"); return false; }
            rule.priority = static_cast<int>(pv->as_int());
            const Canon* ov = msg.payload.field(9);
            if (!ov || ov->kind()!=CanonKind::Uint || ov->as_uint() > static_cast<std::uint64_t>(Outcome::InsufficientEvidence)) { response.payload = err_rec("bad rule outcome"); return false; }
            rule.outcome = static_cast<Outcome>(ov->as_uint());
            if (!dec_constraints_wire(msg.payload, 10, true, rule.required) || !dec_constraints_wire(msg.payload, 11, true, rule.incompatible_with) ||
                !dec_constraints_wire(msg.payload, 15, false, rule.any_of) || !dec_constraints_wire(msg.payload, 16, false, rule.conditions)) { response.payload = err_rec("bad rule constraints"); return false; }
            const Canon* xv = msg.payload.field(14);
            if (xv && (xv->kind()!=CanonKind::Uint || xv->as_uint() > static_cast<std::uint64_t>(RuleKind::PolicyOverride))) { response.payload = err_rec("bad rule kind"); return false; }
            if (xv) rule.kind = static_cast<RuleKind>(xv->as_uint());
            xv = msg.payload.field(17);
            if (xv && xv->kind()==CanonKind::Sequence) for (const auto& e : xv->as_seq()) if (e.kind()==CanonKind::Str) rule.adaptations.push_back(e.as_string());
            rule.provenance = msg.field_str(18);
            xv = msg.payload.field(19);
            if (xv && xv->kind()==CanonKind::Bool) rule.active = xv->as_bool();
            const Canon* lkv = msg.payload.field(12);
            if (lkv && lkv->kind()==CanonKind::Uint) {
                if (lkv->as_uint() > static_cast<std::uint64_t>(ProfileKind::CapabilitySet)) { response.payload = err_rec("bad rule left kind"); return false; }
                rule.left_kind = static_cast<ProfileKind>(lkv->as_uint());
            }
            const Canon* rkv = msg.payload.field(13);
            if (rkv && rkv->kind()==CanonKind::Uint) {
                if (rkv->as_uint() > static_cast<std::uint64_t>(ProfileKind::CapabilitySet)) { response.payload = err_rec("bad rule right kind"); return false; }
                rule.right_kind = static_cast<ProfileKind>(rkv->as_uint());
            }
            { std::lock_guard<std::mutex> lk(mtx_);
              if (epoch != epoch_) { response.payload = err_rec("stale coordinator epoch"); return false; }
              auto it = sources_.find(source);
              if (it == sources_.end() || it->second.boot_id != boot) { response.payload = err_rec("stale SourceBootId"); return false; }
              if (sgen < it->second.generation) { response.payload = err_rec("stale source generation"); return false; }
              const std::string& scope = it->second.scope;
              auto covers = [&](const std::optional<ProfileKind>& k) { return k && scope_allows_kind(scope, *k); };
              bool allowed = scope == rule.domain && (scope_allows_any_kind(scope) || covers(rule.left_kind) || covers(rule.right_kind));
              // Nor may it replace a rule of another domain by naming its id.
              for (const auto& rr : registry_->rule_history(rule.rule_id)) allowed = allowed && rr.rule.domain == scope;
              if (scope != "*" && !allowed) { response.payload = err_rec("source not authorized for domain"); return false; }
            }
            registry_->register_rule(rule);
            { std::lock_guard<std::mutex> lk(mtx_); auto it = sources_.find(source); if (it != sources_.end()) it->second.generation = sgen; }
            response.payload = ack_rec();
            return true;
        }
        case MsgType::RegisterEvidence: {
            std::string source = msg.field_str(1);
            Uuid boot; msg.field_uuid(2, boot);
            std::uint64_t sgen = 0; const Canon* sv = msg.payload.field(3);
            if (sv && sv->kind()==CanonKind::Uint) sgen = sv->as_uint();
            std::uint64_t epoch = 0; const Canon* ev = msg.payload.field(kEpochTag);
            if (ev && ev->kind()==CanonKind::Uint) epoch = ev->as_uint();
            { std::lock_guard<std::mutex> lk(mtx_);
              if (epoch != epoch_) { response.payload = err_rec("stale coordinator epoch"); return false; }
              auto it = sources_.find(source);
              if (it == sources_.end() || it->second.boot_id != boot) { response.payload = err_rec("stale SourceBootId"); return false; }
              if (sgen < it->second.generation) { response.payload = err_rec("stale source generation"); return false; }
              Uuid subject; msg.field_uuid(6, subject);
              if (it->second.scope != "*" && !scope_covers_profile(it->second.scope, subject, true)) { response.payload = err_rec("source not authorized for domain"); return false; }
            }
            EvidenceRecord e;
            msg.field_uuid(12, e.id.value);
            if (e.id.is_zero()) e.id = EvidenceId::genseed();
            e.field = msg.field_str(4);
            const Canon* v = msg.payload.field(5);
            if (!v) { response.payload = err_rec("bad evidence"); return false; }
            e.value = *v;
            msg.field_uuid(6, e.subject);
            e.provenance = msg.field_str(7);
            e.observed_timestamp = msg.field_str(8);
            v = msg.payload.field(9);
            if (v && (v->kind()!=CanonKind::Uint || v->as_uint() > static_cast<std::uint64_t>(EvidenceKind::Unavailable))) { response.payload = err_rec("bad evidence kind"); return false; }
            if (v) e.kind = static_cast<EvidenceKind>(v->as_uint());
            v = msg.payload.field(10); if (v && v->kind()==CanonKind::Bool) e.validated = v->as_bool();
            e.digest_hex = msg.field_str(11);
            e.source = source;
            e.source_generation = Generation{sgen};
            if (!registry_->register_evidence(std::move(e))) { response.payload = err_rec("stale or conflicting evidence"); return false; }
            { std::lock_guard<std::mutex> lk(mtx_); auto it = sources_.find(source); if (it != sources_.end()) it->second.generation = sgen; }
            response.payload = ack_rec();
            return true;
        }
        case MsgType::QueryPair: {
            Uuid left, right;
            if (!msg.field_uuid(1, left) || !msg.field_uuid(2, right)) { response.payload = err_rec("bad query"); return false; }
            CompatibilityDecision d = registry_->evaluate_pair(left, right);
            response.type = MsgType::Decision;
            response.payload = enc_decision_wire(d);
            return true;
        }
        case MsgType::QueryRequirement: {
            Uuid cand, req;
            if (!msg.field_uuid(1, cand) || !msg.field_uuid(2, req)) { response.payload = err_rec("bad query"); return false; }
            CompatibilityDecision d = registry_->evaluate_requirement(cand, req);
            response.type = MsgType::Decision;
            response.payload = enc_decision_wire(d);
            return true;
        }
        case MsgType::Invalidate: {
            std::string source = msg.field_str(1);
            Uuid boot; msg.field_uuid(2, boot);
            std::uint64_t sgen = 0; const Canon* sv = msg.payload.field(3);
            if (sv && sv->kind()==CanonKind::Uint) sgen = sv->as_uint();
            Uuid target; msg.field_uuid(4, target);
            std::string reason = msg.field_str(5);
            std::uint64_t epoch = 0; const Canon* ev = msg.payload.field(kEpochTag);
            if (ev && ev->kind()==CanonKind::Uint) epoch = ev->as_uint();
            { std::lock_guard<std::mutex> lk(mtx_);
              if (epoch != epoch_) { response.payload = err_rec("stale coordinator epoch"); return false; }
              auto it = sources_.find(source);
              if (it == sources_.end() || it->second.boot_id != boot) { response.payload = err_rec("stale SourceBootId"); return false; }
              if (sgen < it->second.generation) { response.payload = err_rec("stale source generation"); return false; }
              if (it->second.scope != "*" && !scope_covers_profile(it->second.scope, target, false)) { response.payload = err_rec("source not authorized for domain"); return false; }
            }
            if (!registry_->invalidate_profile(target, reason)) { response.payload = err_rec("unknown profile"); return false; }
            { std::lock_guard<std::mutex> lk(mtx_); auto it = sources_.find(source); if (it != sources_.end()) it->second.generation = sgen; }
            response.payload = ack_rec();
            return true;
        }
        case MsgType::Snapshot: {
            std::vector<std::uint8_t> snap = registry_->snapshot();
            Canon::Record r = Canon::rec();
            Canon::put_bytes(r, 1, std::string(reinterpret_cast<const char*>(snap.data()), snap.size()));
            response.payload = Canon::mk_record(std::move(r));
            return true;
        }
        case MsgType::Shutdown: {
            response.payload = ack_rec();
            return true;
        }
        default: { response.payload = err_rec("unknown message type"); return false; }
    }
}

} // namespace compat
