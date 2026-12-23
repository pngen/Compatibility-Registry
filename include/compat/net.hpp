#pragma once
#include "compat/canonical.hpp"
#include "compat/id.hpp"
#include "compat/registry.hpp"
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace compat {

// Framed TCP protocol for the distributed Compatibility Registry.
// Strict framing: [magic 0x43524E57][version u8][type u8][len u32 BE][payload][crc32 u32 BE].
enum class MsgType : std::uint8_t {
    RegisterSource = 1,
    RegisterProfile = 2,
    RegisterRule = 3,
    RegisterEvidence = 4,
    QueryPair = 5,
    QueryRequirement = 6,
    Decision = 7,
    Invalidate = 8,
    Snapshot = 9,
    Ack = 10,
    Error = 11,
    Shutdown = 12
};

inline const char* msg_type_name(MsgType t) noexcept {
    switch (t) {
        case MsgType::RegisterSource: return "REGISTER_SOURCE";
        case MsgType::RegisterProfile: return "REGISTER_PROFILE";
        case MsgType::RegisterRule: return "REGISTER_RULE";
        case MsgType::RegisterEvidence: return "REGISTER_EVIDENCE";
        case MsgType::QueryPair: return "QUERY_PAIR";
        case MsgType::QueryRequirement: return "QUERY_REQUIREMENT";
        case MsgType::Decision: return "DECISION";
        case MsgType::Invalidate: return "INVALIDATE";
        case MsgType::Snapshot: return "SNAPSHOT";
        case MsgType::Ack: return "ACK";
        case MsgType::Error: return "ERROR";
        case MsgType::Shutdown: return "SHUTDOWN";
    }
    return "?";
}

struct NetMessage {
    MsgType type = MsgType::Ack;
    Canon payload;     // request/response fields
    // typed payload accessors
    std::size_t field_uuid(std::uint32_t tag, Uuid& out) const;
    std::string field_str(std::uint32_t tag) const;
};

std::vector<std::uint8_t> frame_message(MsgType type, const Canon& payload);
// Returns the decoded message and consumes frame bytes. Throws on framing error.
NetMessage unframe_message(std::span<const std::uint8_t> bytes, std::size_t& consumed);

// --- Coordinator server (runs in its own OS process) ---
// Serves framed requests on the given port. Each connection is handled
// serially; registry state is protected by its own mutex (no network I/O under it).
class CoordinatorServer {
public:
    explicit CoordinatorServer(std::uint16_t port);
    CoordinatorServer(std::uint16_t port, std::unique_ptr<CompatibilityRegistry> seed);
    ~CoordinatorServer();
    // Binds the loopback port (0 = any free one, see port()); false with a reason
    // when it is not available.
    bool start(std::string& err);
    void run();            // starts if necessary and serves until shutdown or stop()
    void stop();           // from any thread; final
    std::uint16_t port() const { return port_; }
private:
    struct SourceInfo { Uuid boot_id; std::uint64_t generation = 1; std::string scope; };
    bool handle_request(const NetMessage& msg, NetMessage& response);
    bool scope_covers_profile(const std::string& scope, const Uuid& id, bool if_unknown) const;
    void close_listener();
    std::uint16_t port_;
    std::mutex net_mtx_;         // guards the two sockets
    std::uint64_t socket_ = 0;   // raw listening socket
    std::uint64_t client_ = 0;   // connection being served
    std::atomic<bool> stopping_{false};
    std::unique_ptr<CompatibilityRegistry> registry_ = std::make_unique<CompatibilityRegistry>();
    std::mutex mtx_;
    std::uint64_t epoch_ = 1;
    std::map<std::string, SourceInfo> sources_;
    std::map<Uuid, std::string> profile_domains_;   // domain each profile was published under
};

// --- Source / consumer client ---
class RegistryClient {
public:
    explicit RegistryClient(std::uint16_t port);
    ~RegistryClient();
    bool connect(std::string& err);
    void close();
    bool send(MsgType type, const Canon& payload, NetMessage& response, std::string& err);

    // Handy typed ops (all report coordinator epoch / source / generation in the response).
    bool register_source(const std::string& source, const std::string& scope, Uuid& boot_id, std::string& err);
    bool register_profile(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                          const Canon& profile, ProfileKind kind, const std::string& domain,
                          Uuid& profile_id, std::string& err);
    bool register_rule(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                       const CompatibilityRule& rule, std::string& err);
    bool register_evidence(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                           const EvidenceRecord& ev, std::string& err);
    bool query_pair(const Uuid& left, const Uuid& right, CompatibilityDecision& dec, std::string& err);
    bool query_requirement(const Uuid& candidate, const Uuid& requirement, CompatibilityDecision& dec, std::string& err);
    bool invalidate(const std::string& source, const Uuid& boot_id, std::uint64_t source_gen,
                    const Uuid& target, const std::string& reason, std::string& err);
    bool snapshot(std::string& err);
    bool shutdown(std::string& err);
    void set_epoch(std::uint64_t e) { epoch_ = e; }
    std::uint64_t epoch() const { return epoch_; }
    // Oldest generation the coordinator accepts from the source registered last.
    std::uint64_t source_generation() const { return source_generation_; }
private:
    std::uint16_t port_;
    std::uint64_t socket_ = 0;
    bool connected_ = false;
    std::uint64_t epoch_ = 0;   // coordinator epoch learned at RegisterSource
    std::uint64_t source_generation_ = 1;
};

} // namespace compat
