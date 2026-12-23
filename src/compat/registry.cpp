#include "compat/registry.hpp"
#include <algorithm>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
#include <utility>
#include <functional>
#include <atomic>
#include <cstdio>
#include <unordered_set>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#endif

namespace compat {

// ---------------------------------------------------------------------------
// Hash helpers
// ---------------------------------------------------------------------------
std::size_t DigestHash::operator()(const Sha256::Digest& d) const noexcept {
    std::size_t h = 14695981039346656037ull;
    for (unsigned char b : d) { h ^= static_cast<std::size_t>(b); h *= 1099511628211ull; }
    return h;
}

static Uuid digest_to_uuid(const Sha256::Digest& d) {
    Uuid::Bytes b{};
    std::copy_n(d.begin(), 16, b.begin());
    return Uuid(b);
}

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------
CompatibilityRegistry::CompatibilityRegistry() = default;

RegistryGeneration CompatibilityRegistry::current_registry_generation() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return RegistryGeneration{Generation{registry_gen_}};
}

// ---------------------------------------------------------------------------
// Dependency graph
// ---------------------------------------------------------------------------
void CompatibilityRegistry::add_dependency(Uuid id, const std::vector<Uuid>& deps) {
    // remove any prior edges from id, then add fresh ones. Reverse edges updated.
    remove_dependency(id);
    for (const auto& d : deps) {
        if (d == id) continue;   // only in snapshots of earlier versions; registration rejects it
        auto& out = deps_[id];
        if (std::find(out.begin(), out.end(), d) != out.end()) continue;
        out.push_back(d);
        reverse_[d].push_back(id);
    }
}

void CompatibilityRegistry::remove_dependency(Uuid id) {
    if (deps_.count(id)) {
        for (const auto& d : deps_[id]) {
            auto it = reverse_.find(d);
            if (it != reverse_.end()) {
                auto& v = it->second;
                v.erase(std::remove(v.begin(), v.end(), id), v.end());
                if (v.empty()) reverse_.erase(it);
            }
        }
        deps_.erase(id);
    }
}

bool CompatibilityRegistry::dfs_cycle(const std::unordered_map<Uuid, std::vector<Uuid>, UuidHash>& g,
                                      const Uuid& n, std::unordered_map<Uuid, int, UuidHash>& color) {
    // Explicit stack: a long dependency chain must not exhaust the thread's own.
    std::vector<std::pair<Uuid, std::size_t>> stack{{n, 0}};
    color[n] = 1; // visiting
    while (!stack.empty()) {
        const Uuid cur = stack.back().first;
        auto it = g.find(cur);
        if (it == g.end() || stack.back().second == it->second.size()) { color[cur] = 2; stack.pop_back(); continue; }  // done
        const Uuid next = it->second[stack.back().second++];
        int& c = color[next];
        if (c == 1) return true;
        if (c == 0) { c = 1; stack.emplace_back(next, 0); }
    }
    return false;
}

bool CompatibilityRegistry::has_cycle() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::unordered_map<Uuid, int, UuidHash> color;
    for (const auto& [id, d] : deps_) {
        if (color.find(id) == color.end() || color[id] == 0) {
            if (dfs_cycle(deps_, id, color)) return true;
        }
    }
    return false;
}

bool CompatibilityRegistry::create_cycle(Uuid from, const std::vector<Uuid>& to) const {
    // The stored graph is acyclic, so a new cycle has to lead back to `from`.
    std::vector<Uuid> stack(to);
    std::unordered_set<Uuid, UuidHash> seen;
    while (!stack.empty()) {
        const Uuid cur = stack.back(); stack.pop_back();
        if (cur == from) return true;   // includes a profile that depends on itself
        if (!seen.insert(cur).second) continue;
        auto it = deps_.find(cur);
        if (it != deps_.end()) stack.insert(stack.end(), it->second.begin(), it->second.end());
    }
    return false;
}

// ---------------------------------------------------------------------------
// Profile lifecycle
// ---------------------------------------------------------------------------
// Whatever is accepted has to survive snapshot() and recover(): the decoder
// allows 128 levels, of which the snapshot uses 3 above a profile payload and 6
// above a rule or evidence value.
static bool depth_within(const Canon& c, std::size_t left) {
    auto deeper = [&](const Canon& e) { return left > 0 && depth_within(e, left - 1); };
    if (c.kind() == CanonKind::Sequence) return std::all_of(c.as_seq().begin(), c.as_seq().end(), deeper);
    if (c.kind() == CanonKind::Record) return std::all_of(c.as_record().begin(), c.as_record().end(), [&](const auto& f) { return deeper(f.second); });
    return true;
}
static constexpr std::size_t kPayloadDepth = 125, kValueDepth = 122;

static void check_profile(const ProfileRecord& rec) {
    if (rec.kind > ProfileKind::CapabilitySet) throw std::runtime_error("profile: invalid kind");
    if (rec.payload.kind() != CanonKind::Record) throw std::runtime_error("profile: payload is not a canonical record");
    if (!depth_within(rec.payload, kPayloadDepth)) throw std::runtime_error("profile: payload nested too deeply");
}

ProfileId CompatibilityRegistry::register_profile(ProfileKind kind, Canon payload, std::vector<Uuid> deps, std::string provenance) {
    ProfileRecord rec;
    rec.kind = kind;
    rec.id = Uuid::genseed();
    rec.payload = std::move(payload);
    rec.deps = std::move(deps);
    rec.provenance = std::move(provenance);
    return register_profile(std::move(rec));
}

ProfileId CompatibilityRegistry::register_profile(ProfileRecord rec) {
    std::lock_guard<std::mutex> lk(mutex_);
    check_profile(rec);
    if (rec.id.is_zero()) rec.id = Uuid::genseed();   // no identity given: records without one must not collide
    rec.active = true;
    rec.superseded = false;
    rec.fingerprint = canonical_fingerprint_hex(rec.payload);
    // Idempotent: identical content + deps returns the existing identity.
    auto it = profiles_.find(rec.id);
    if (it != profiles_.end()) {
        auto& hist = it->second;
        const ProfileRecord& latest = hist.back();
        if (latest.active && latest.fingerprint == rec.fingerprint && latest.deps == rec.deps && latest.kind == rec.kind) {
            return ProfileId{rec.id};
        }
    }
    // Reject dependency cycles before mutating authoritative state (the current
    // generation used to be marked superseded first, so a rejected update left
    // the profile with no active generation).
    if (create_cycle(rec.id, rec.deps)) {
        throw std::runtime_error("register_profile: dependency cycle rejected for " + rec.id.to_string());
    }
    // Assign a generation.
    Generation gen{1};
    if (it != profiles_.end()) {
        gen.value = it->second.back().generation.value + 1;
        // New generation: supersede the current latest in place (mark superseded).
        for (auto& p : it->second) { if (p.active) { p.active = false; p.superseded = true; } }
    }
    rec.generation = gen;
    profiles_[rec.id].push_back(rec);
    add_dependency(rec.id, rec.deps);
    registry_gen_++;
    return ProfileId{rec.id};
}

ProfileId CompatibilityRegistry::supersede_profile(ProfileKind kind, Uuid id, Canon payload, std::vector<Uuid> deps, std::string provenance) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = profiles_.find(id);
    if (it == profiles_.end()) {
        throw std::runtime_error("supersede_profile: unknown profile " + id.to_string());
    }
    ProfileRecord rec;
    rec.kind = kind;
    rec.id = id;
    rec.payload = std::move(payload);
    rec.deps = std::move(deps);
    rec.provenance = std::move(provenance);
    check_profile(rec);
    rec.fingerprint = canonical_fingerprint_hex(rec.payload);
    const ProfileRecord& latest = it->second.back();
    if (latest.active && latest.fingerprint == rec.fingerprint && latest.deps == rec.deps && latest.kind == rec.kind) {
        return ProfileId{id}; // no semantic change
    }
    // Reject dependency cycles before mutating authoritative state.
    if (create_cycle(id, rec.deps)) {
        throw std::runtime_error("supersede_profile: dependency cycle rejected for " + id.to_string());
    }
    rec.generation = Generation{latest.generation.value + 1};
    for (auto& p : it->second) { if (p.active) { p.active = false; p.superseded = true; } }
    remove_dependency(id);
    it->second.push_back(rec);
    add_dependency(id, rec.deps);
    registry_gen_++;
    return ProfileId{id};
}

bool CompatibilityRegistry::invalidate_profile(Uuid id, std::string reason) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = profiles_.find(id);
    if (it == profiles_.end()) return false;
    Invalidation inv;
    inv.target = id;
    inv.generation = Generation{it->second.back().generation.value};
    inv.reason = std::move(reason);
    inv.fingerprint_before = it->second.back().fingerprint;
    invalidations_.push_back(std::move(inv));
    for (auto& p : it->second) { p.active = false; p.superseded = true; }
    registry_gen_++;
    return true;
}

const ProfileRecord* CompatibilityRegistry::find_profile(Uuid id, bool include_history) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = profiles_.find(id);
    if (it == profiles_.end()) return nullptr;
    if (!include_history) {
        const ProfileRecord& last = it->second.back();
        if (last.active) return &last;
        // search newest active
        for (auto rit = it->second.rbegin(); rit != it->second.rend(); ++rit) {
            if (rit->active) return &*rit;
        }
        return nullptr; // invalidated
    }
    return &it->second.back();
}

std::vector<ProfileRecord> CompatibilityRegistry::history_of(Uuid id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<ProfileRecord> out;
    auto it = profiles_.find(id);
    if (it != profiles_.end()) out.assign(it->second.begin(), it->second.end());
    return out;
}

std::vector<ProfileRecord> CompatibilityRegistry::current_by_kind(ProfileKind kind) const {
    std::vector<ProfileRecord> out;
    for (const auto& [id, hist] : profiles_) {
        for (auto rit = hist.rbegin(); rit != hist.rend(); ++rit) {
            if (rit->active) { out.push_back(*rit); break; }
        }
    }
    out.erase(std::remove_if(out.begin(), out.end(), [&](const ProfileRecord& p){ return p.kind != kind; }), out.end());
    std::sort(out.begin(), out.end(), [](const ProfileRecord& a, const ProfileRecord& b){ return a.id < b.id; });
    (void)kind;
    return out;
}

std::vector<ProfileRecord> CompatibilityRegistry::query_by_kind(ProfileKind kind) const {
    std::lock_guard<std::mutex> lk(mutex_);
    return current_by_kind(kind);
}

// ---------------------------------------------------------------------------
// Rules
// ---------------------------------------------------------------------------
static void check_rule(const CompatibilityRule& rule) {
    bool ok = rule.kind <= RuleKind::PolicyOverride && rule.outcome <= Outcome::InsufficientEvidence;
    for (const auto& k : {rule.left_kind, rule.right_kind}) ok = ok && (!k || *k <= ProfileKind::CapabilitySet);
    for (const auto* list : {&rule.required, &rule.any_of, &rule.incompatible_with, &rule.conditions}) {
        for (const auto& c : *list) {
            ok = ok && c.op <= PredOp::Truthy && depth_within(c.expected, kValueDepth) && depth_within(c.expected2, kValueDepth);
            for (const auto& v : c.set) ok = ok && depth_within(v, kValueDepth);
        }
    }
    if (!ok) throw std::runtime_error("rule: invalid enumerator or value nested too deeply");
}

// Makes `rule` the current generation of its identity; the replaced one stays
// in the history. Caller holds the lock.
void CompatibilityRegistry::install_rule(CompatibilityRule rule) {
    auto it = rules_.find(rule.rule_id);
    if (it != rules_.end()) {
        RuleRecord old = std::move(it->second);
        old.active = false; old.rule.active = false; old.superseded = true;
        rule_history_.push_back(std::move(old));
    }
    RuleRecord rr; rr.active = rule.active; rr.superseded = !rule.active;
    const Uuid id = rule.rule_id;
    rr.rule = std::move(rule);
    rules_[id] = std::move(rr);
    registry_gen_++;
}

CompatibilityRuleId CompatibilityRegistry::register_rule(CompatibilityRule rule) {
    std::lock_guard<std::mutex> lk(mutex_);
    check_rule(rule);
    if (rule.rule_id.is_zero()) rule.rule_id = CompatibilityRuleId::genseed();   // rules without an identity must not replace one another
    auto it = rules_.find(rule.rule_id);
    // A known rule continues its own generations, also after it was disabled;
    // a generation given by the caller cannot take it back to an earlier one.
    if (it != rules_.end()) {
        rule.generation.value = std::max(rule.generation.value, it->second.rule.generation.value + 1);
    } else if (rule.generation.value == 0) {
        rule.generation.value = ++rule_gen_;
    }
    const CompatibilityRuleId id = rule.rule_id;
    install_rule(std::move(rule));
    return id;
}

bool CompatibilityRegistry::supersede_rule(CompatibilityRuleId id, CompatibilityRule rule) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = rules_.find(id);
    if (it == rules_.end()) return false;
    check_rule(rule);
    rule.rule_id = id;
    rule.generation.value = it->second.rule.generation.value + 1;
    install_rule(std::move(rule));
    return true;
}

bool CompatibilityRegistry::disable_rule(CompatibilityRuleId id) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = rules_.find(id);
    if (it == rules_.end()) return false;
    it->second.active = false;
    it->second.rule.active = false;
    it->second.superseded = true;
    registry_gen_++;
    return true;
}

std::vector<CompatibilityRule> CompatibilityRegistry::active_rules() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<CompatibilityRule> out;
    for (const auto& [id, rr] : rules_) if (rr.active) out.push_back(rr.rule);
    std::sort(out.begin(), out.end(), [](const CompatibilityRule& a, const CompatibilityRule& b) { return a.rule_id < b.rule_id; });
    return out;
}

std::vector<RuleRecord> CompatibilityRegistry::rule_history(CompatibilityRuleId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<RuleRecord> out;
    for (const auto& rr : rule_history_) if (rr.rule.rule_id == id) out.push_back(rr);
    auto it = rules_.find(id);
    if (it != rules_.end()) out.push_back(it->second);
    return out;
}

// ---------------------------------------------------------------------------
// Evidence
// ---------------------------------------------------------------------------
static Canon enc_evidence(const EvidenceRecord& e);

bool CompatibilityRegistry::register_evidence(EvidenceRecord ev) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (ev.kind > EvidenceKind::Unavailable || !depth_within(ev.value, kValueDepth)) return false;
    // Evidence from a source at an older generation than the newest seen from
    // that source is stale and is discarded.
    if (!ev.source.empty()) {
        auto it = source_generation_.find(ev.source);
        if (it != source_generation_.end() && ev.source_generation.value < it->second) return false;
    }
    if (ev.id.is_zero()) ev.id = EvidenceId::genseed();   // records without an identity must not replace one another
    auto it = evidence_.find(ev.id);
    if (it != evidence_.end()) {
        if (canonical_encode(enc_evidence(it->second)) == canonical_encode(enc_evidence(ev))) return true;
        // Recorded evidence is replaced by a newer generation of its own source only, never edited.
        if (it->second.source != ev.source || ev.source_generation.value <= it->second.source_generation.value) return false;
    }
    if (!ev.source.empty()) source_generation_[ev.source] = ev.source_generation.value;
    evidence_[ev.id] = std::move(ev);
    evidence_gen_++;
    registry_gen_++;
    return true;
}

Generation CompatibilityRegistry::source_generation(const std::string& source) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = source_generation_.find(source);
    return Generation{it == source_generation_.end() ? 0u : it->second};
}

const EvidenceRecord* CompatibilityRegistry::find_evidence(EvidenceId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = evidence_.find(id);
    if (it == evidence_.end()) return nullptr;
    return &it->second;
}

// ---------------------------------------------------------------------------
// Policy
// ---------------------------------------------------------------------------
void CompatibilityRegistry::set_policy(PolicyId policy) {
    std::lock_guard<std::mutex> lk(mutex_);
    policy_id_ = policy;
    policy_gen_++;
    registry_gen_++;
}

// ---------------------------------------------------------------------------
// Rule evaluation
// ---------------------------------------------------------------------------
struct RuleEval {
    bool definite = false;
    bool incompat = false;
    bool missing = false;
    bool veto_unknown = false;   // an incompatibility clause lacks evidence
    Outcome outcome = Outcome::Unknown;
    std::vector<ConstraintItem> satisfied;
    std::vector<ConstraintItem> failed;
    std::vector<std::string> adaptations;
    std::vector<std::string> missing_evidence;
    const CompatibilityRule* rule = nullptr;
};


// The name of a field the constraint needs and the profile does not state, or
// nullptr. The profile types write a value that was not observed as an empty
// string, so that is unknown too: two unknown values are not equal values.
static const std::string* missing_field(const Constraint& c, const ProfileRecord& l, const ProfileRecord& r) {
    auto stated = [](const ProfileRecord& p, const std::string& field) {
        const std::optional<Canon> v = resolve_profile_field(p.kind, p.payload, field);
        return v && !v->is_null() && !(v->kind() == CanonKind::Str && v->as_string().empty());
    };
    if (!stated(l, c.field)) return &c.field;
    if (!c.right_field.empty() && !stated(r, c.right_field)) return &c.right_field;
    return nullptr;
}

static RuleEval eval_clauses(const CompatibilityRule& rule, const ProfileRecord& l, const ProfileRecord& r);

static RuleEval eval_rule(const CompatibilityRule& rule, const ProfileRecord& l, const ProfileRecord& r) {
    RuleEval e = eval_clauses(rule, l, r);
    // EXACT is proven by identical content alone, never by a rule.
    if (e.outcome == Outcome::Exact) e.outcome = Outcome::Compatible;
    // An incompatibility clause that could not be checked may be the one that
    // applies: nothing positive follows from the rest of the rule.
    if (e.veto_unknown && is_positive(e.outcome)) { e.outcome = Outcome::InsufficientEvidence; e.adaptations.clear(); }
    return e;
}

static RuleEval eval_clauses(const CompatibilityRule& rule, const ProfileRecord& l, const ProfileRecord& r) {
    RuleEval e; e.rule = &rule;
    const ProfileKind lk = l.kind, rk = r.kind;

    // Explicit-incompatibility clauses (any match -> INCOMPATIBLE, defensively).
    for (const auto& c : rule.incompatible_with) {
        if (const std::string* f = missing_field(c, l, r)) { e.missing = e.veto_unknown = true; e.missing_evidence.push_back(*f); continue; }
        std::string ok, notk;
        if (c.evaluate(l.payload, r.payload, lk, rk, ok, notk)) {
            e.definite = true; e.incompat = true; e.outcome = Outcome::Incompatible;
            e.failed.push_back(ConstraintItem{c.field, ok, notk, false, "incompatibility applies: " + ok});
            return e;
        }
        e.satisfied.push_back(ConstraintItem{c.field, ok, notk, true, "incompatibility does not apply: " + notk});
    }

    // Required conjunction.
    bool all = true;
    for (const auto& c : rule.required) {
        if (const std::string* f = missing_field(c, l, r)) {
            e.missing = true;
            e.missing_evidence.push_back(*f);
            e.failed.push_back(ConstraintItem{c.field, std::string(), std::string(), false, "missing evidence"});
            all = false;
            continue;
        }
        std::string ok, notk;
        if (c.evaluate(l.payload, r.payload, lk, rk, ok, notk)) {
            e.satisfied.push_back(ConstraintItem{c.field, ok, notk, true, ok});
        } else {
            e.failed.push_back(ConstraintItem{c.field, ok, notk, false, notk});
            all = false;
        }
    }
    if (!all) {
        if (e.missing) { e.definite = true; e.outcome = Outcome::InsufficientEvidence; }
        else { e.definite = false; e.outcome = Outcome::Unknown; }
        return e;
    }

    // Allowed disjunction (at least one; if provided).
    if (!rule.any_of.empty()) {
        bool any = false, any_missing = false;
        std::vector<std::string> unknown;
        for (const auto& c : rule.any_of) {
            if (const std::string* f = missing_field(c, l, r)) { any_missing = true; unknown.push_back(*f); continue; }
            std::string ok, notk;
            if (c.evaluate(l.payload, r.payload, lk, rk, ok, notk)) { any = true; e.satisfied.push_back(ConstraintItem{c.field, ok, notk, true, ok}); break; }
            e.failed.push_back(ConstraintItem{c.field, ok, notk, false, notk});
        }
        if (!any) {
            if (any_missing) {
                e.missing = true; e.definite = true; e.outcome = Outcome::InsufficientEvidence;
                e.missing_evidence.insert(e.missing_evidence.end(), unknown.begin(), unknown.end());
            }
            else { e.definite = false; e.outcome = Outcome::Unknown; }
            return e;
        }
    }

    // Kind-specific result.
    switch (rule.kind) {
        case RuleKind::Conditional: {
            bool cond = true, unknown = false;
            for (const auto& c : rule.conditions) {
                if (const std::string* f = missing_field(c, l, r)) { e.missing = unknown = true; e.missing_evidence.push_back(*f); continue; }
                std::string ok, notk;
                if (!c.evaluate(l.payload, r.payload, lk, rk, ok, notk)) { cond = false; e.failed.push_back(ConstraintItem{c.field, ok, notk, false, notk}); }
            }
            e.definite = true;
            if (cond && unknown) { e.outcome = Outcome::InsufficientEvidence; return e; }   // not known to be unmet, not known to hold
            e.outcome = cond ? rule.outcome : Outcome::Conditional;
            e.adaptations = rule.adaptations;
            return e;
        }
        case RuleKind::Adaptation: {
            e.definite = true; e.outcome = Outcome::CompatibleWithAdaptation; e.adaptations = rule.adaptations; return e;
        }
        case RuleKind::ExplicitIncompat: {
            e.definite = true; e.outcome = Outcome::Incompatible; e.adaptations = rule.adaptations; return e;
        }
        default: {
            e.definite = true; e.outcome = rule.outcome; e.adaptations = rule.adaptations; return e;
        }
    }
}

// Deterministic decision identity from the evaluation inputs.
static Uuid decision_identity(const Uuid& left, const Uuid& right, std::uint64_t registry_gen, bool requirement, const Uuid& policy) {
    Canon::Record ir = Canon::rec();
    Canon::put_uuid(ir, 1, left);
    Canon::put_uuid(ir, 2, right);
    Canon::put_uint(ir, 3, registry_gen);
    Canon::put_str(ir, 4, requirement ? "requirement" : "pair");
    Canon::put_bool(ir, 5, requirement);
    Canon::put_uuid(ir, 6, policy);
    return digest_to_uuid(canonical_fingerprint(Canon::mk_record(std::move(ir))));
}

static bool identical(const ProfileRecord& a, const ProfileRecord& b) {
    // Field tags mean something else in every kind, so equal content is an equal identity only within one.
    return a.kind == b.kind && a.fingerprint == b.fingerprint;
}

// ---------------------------------------------------------------------------
// Core deterministic evaluator (the caller holds the lock)
// ---------------------------------------------------------------------------
CompatibilityDecision CompatibilityRegistry::evaluate_locked(Uuid left, Uuid right, bool requirement) const {
    CompatibilityDecision d;
    d.left = left; d.right = right;
    d.policy_id = policy_id_;
    d.policy_generation = Generation{policy_gen_};
    d.registry_generation = Generation{registry_gen_};
    d.decision_id = decision_identity(left, right, registry_gen_, requirement, policy_id_);   // every decision has one, whatever its outcome
    d.counterfactual = false;
    d.provenance.push_back("deterministic rule resolution");

    auto lit = profiles_.find(left);
    auto rit = profiles_.find(right);
    const ProfileRecord* l = nullptr; const ProfileRecord* r = nullptr;
    auto newest_active = [&](const auto& it) -> const ProfileRecord* {
        if (it == profiles_.end()) return nullptr;
        for (auto cit = it->second.rbegin(); cit != it->second.rend(); ++cit) if (cit->active) return &*cit;
        return nullptr;
    };
    l = newest_active(lit); r = newest_active(rit);
    if (!l || !r) {
        d.outcome = Outcome::Unknown;
        d.explanation = "pair cannot be evaluated: one or both profiles are absent or invalidated";
        d.digest = d.compute_digest();
        return d;
    }

    d.left = l->id; d.right = r->id;
    if (identical(*l, *r)) {
        d.outcome = Outcome::Exact;
        d.provenance.push_back("identical canonical identity (exact)");
        d.satisfied.push_back(ConstraintItem{"canonical_fingerprint", l->fingerprint, r->fingerprint, true, "identical"});
        d.digest = d.compute_digest();
        d.explanation = explain_text(d);
        return d;
    }

    const std::string scope = requirement ? "requirement" : "pair";

    // Gather applicable active rules, deterministically ordered.
    std::vector<CompatibilityRule> cand;
    for (const auto& [id, rr] : rules_) {
        if (!rr.active) continue;
        const CompatibilityRule& rule = rr.rule;
        if (rule.scope != scope) continue;
        if (rule.left_kind && *rule.left_kind != l->kind) continue;
        if (rule.right_kind && *rule.right_kind != r->kind) continue;
        cand.push_back(rule);
    }
    std::sort(cand.begin(), cand.end(), [](const CompatibilityRule& a, const CompatibilityRule& b) {
        if (a.priority != b.priority) return a.priority > b.priority;
        return a.rule_id < b.rule_id;
    });

    // The highest-priority applicable rule is the authoritative candidate even when
    // it yields Unknown/InsufficientEvidence, so the decision records which rule
    // generation governed the evaluation (for deterministic explanation/replay).
    const CompatibilityRule* authoritative = cand.empty() ? nullptr : &cand[0];

    std::vector<RuleEval> definite;
    bool any_rule_missing = false;
    for (const auto& rule : cand) {
        RuleEval e = eval_rule(rule, *l, *r);
        if (e.missing) any_rule_missing = true;
        if (e.definite && e.outcome != Outcome::Unknown) {
            definite.push_back(std::move(e));
        }
    }

    if (!definite.empty()) {
        const RuleEval& best = definite[0];
        d.outcome = best.outcome;
        if (best.rule) { d.rule_id = best.rule->rule_id.value; d.rule_generation = best.rule->generation; }
        d.satisfied = best.satisfied;
        d.failed = best.failed;
        d.adaptations = best.adaptations;
        d.missing_evidence = best.missing_evidence;
        if (best.rule) d.provenance.push_back("rule " + best.rule->rule_id.to_string() + " (priority " + std::to_string(best.rule->priority) + ")");
        // Explicit conflict surfacing.
        for (const auto& other : definite) {
            if (&other != &best && other.outcome != best.outcome) {
                d.provenance.push_back("conflict: rule " + (other.rule ? other.rule->rule_id.to_string() : std::string("?")) +
                                       " yielded " + outcome_name(other.outcome) + "; deterministic policy chose highest priority");
            }
        }
    }
    if (definite.empty() && authoritative) {
        d.rule_id = authoritative->rule_id.value;
        d.rule_generation = authoritative->generation;
        d.provenance.push_back("authoritative rule " + authoritative->rule_id.to_string() + " (generation " + std::to_string(authoritative->generation.value) + ")");
    }
    if (definite.empty()) {
        if (any_rule_missing) {
            d.outcome = Outcome::InsufficientEvidence;
            d.provenance.push_back("one or more rules needed evidence that is not present");
        } else {
            d.outcome = Outcome::Unknown;
            d.provenance.push_back("no rule establishes compatibility; profiles differ");
        }
    }

    d.digest = d.compute_digest();
    if (!requirement) { /* authoritative only from pair */ }
    d.explanation = explain_text(d);
    return d;
}

CompatibilityDecision CompatibilityRegistry::evaluate_pair(Uuid left, Uuid right) const {
    std::lock_guard<std::mutex> lk(mutex_);
    CompatibilityDecision d = evaluate_locked(left, right, false);
    decisions_[d.decision_id] = d;
    return d;
}

CompatibilityDecision CompatibilityRegistry::evaluate_requirement(Uuid candidate, Uuid requirement) const {
    std::lock_guard<std::mutex> lk(mutex_);
    CompatibilityDecision d = evaluate_locked(candidate, requirement, true);
    decisions_[d.decision_id] = d;
    return d;
}

std::optional<CompatibilityDecision> CompatibilityRegistry::find_decision(CompatibilityDecisionId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = decisions_.find(id.value);
    if (it == decisions_.end()) return std::nullopt;
    return it->second;
}

std::optional<CompatibilityDecision> CompatibilityRegistry::replay_decision(CompatibilityDecisionId id) const {
    return find_decision(id);
}

// ---------------------------------------------------------------------------
// Dependency queries / invalidation propagation
// ---------------------------------------------------------------------------
std::vector<Uuid> CompatibilityRegistry::dependencies_of(Uuid id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = deps_.find(id);
    if (it == deps_.end()) return {};
    return it->second;
}

std::vector<Uuid> CompatibilityRegistry::dependents_of(Uuid id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = reverse_.find(id);
    if (it == reverse_.end()) return {};
    std::vector<Uuid> out = it->second;
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

void CompatibilityRegistry::propagate_invalidation(Uuid id) {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<Uuid> stack{id};
    std::unordered_set<Uuid, UuidHash> seen{id};
    bool changed = false;
    while (!stack.empty()) {
        Uuid cur = stack.back(); stack.pop_back();
        auto it = profiles_.find(cur);
        // A profile that is already invalid keeps the reason it was invalidated for.
        if (it != profiles_.end() && std::any_of(it->second.begin(), it->second.end(), [](const ProfileRecord& p) { return p.active; })) {
            changed = true;
            for (auto& p : it->second) { p.active = false; p.superseded = true; }
            Invalidation inv; inv.target = cur;
            inv.generation = Generation{it->second.empty() ? 0u : it->second.back().generation.value};
            inv.reason = "propagated invalidation from dependency";
            inv.fingerprint_before = it->second.empty() ? std::string() : it->second.back().fingerprint;
            invalidations_.push_back(std::move(inv));
        }
        auto dit = reverse_.find(cur);
        if (dit != reverse_.end()) {
            for (const auto& n : dit->second) {
                if (seen.insert(n).second) stack.push_back(n);
            }
        }
    }
    if (changed) registry_gen_++;
}

// ---------------------------------------------------------------------------
// Counterfactual (derived only; never mutates authoritative state)
// ---------------------------------------------------------------------------
CompatibilityDecision CompatibilityRegistry::counterfactual_pair(Uuid left, Uuid right, std::vector<CounterfactualEdit> edits) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto newest = [&](Uuid id) -> const ProfileRecord* {
        auto it = profiles_.find(id);
        if (it == profiles_.end()) return nullptr;
        for (auto cit = it->second.rbegin(); cit != it->second.rend(); ++cit) if (cit->active) return &*cit;
        return nullptr;
    };
    const ProfileRecord* l = newest(left);
    const ProfileRecord* r = newest(right);
    CompatibilityDecision d;
    d.left = left; d.right = right; d.registry_generation = Generation{registry_gen_};
    d.policy_id = policy_id_;
    d.policy_generation = Generation{policy_gen_};

    if (!l || !r) { d.outcome = Outcome::Unknown; d.counterfactual = true; d.provenance.push_back("counterfactual: profile absent"); d.digest = d.compute_digest(); return d; }

    ProfileRecord l2 = *l, r2 = *r;
    for (const auto& ed : edits) {
        // The side that states the field, right before left; a field neither
        // side states yet is added to the first side whose kind has it.
        const bool on_right = resolve_profile_field(r2.kind, r2.payload, ed.field).has_value();
        const bool on_left = resolve_profile_field(l2.kind, l2.payload, ed.field).has_value();
        bool applied = false;
        for (ProfileRecord* target : {on_right ? &r2 : &l2, on_right || on_left ? nullptr : &r2}) {
            if (!target || applied) continue;
            try {
                target->payload = apply_profile_field_edit(target->kind, target->payload, ed.field, ed.value);
                target->fingerprint = canonical_fingerprint_hex(target->payload);
                applied = true;
            } catch (const std::runtime_error&) {
                // this kind has no such field
            }
        }
        if (!applied) d.missing_evidence.push_back(ed.field);
    }
    if (!d.missing_evidence.empty() || identical(l2, r2)) {
        // An edit that applies to neither side leaves the question unanswered.
        d.counterfactual = true;
        d.outcome = d.missing_evidence.empty() ? Outcome::Exact : Outcome::Unknown;
        d.provenance.push_back(d.missing_evidence.empty() ? "identical canonical identity (exact)" : "counterfactual: neither profile has the edited field");
        d.provenance.push_back("counterfactual (derived) -- never authoritative");
        d.digest = d.compute_digest();
        d.explanation = explain_text(d);
        return d;
    }

    d.counterfactual = true;
    d.outcome = Outcome::Unknown;
    std::vector<CompatibilityRule> cand;
    for (const auto& [id, rr] : rules_) {
        if (!rr.active) continue;
        const CompatibilityRule& rule = rr.rule;
        if (rule.scope != "pair" && rule.scope != "counterfactual") continue;
        if (rule.left_kind && *rule.left_kind != l2.kind) continue;
        if (rule.right_kind && *rule.right_kind != r2.kind) continue;
        cand.push_back(rule);
    }
    std::sort(cand.begin(), cand.end(), [](const CompatibilityRule& a, const CompatibilityRule& b) {
        if (a.priority != b.priority) return a.priority > b.priority; return a.rule_id < b.rule_id;
    });
    std::vector<RuleEval> definite;
    bool any_missing = false;
    for (const auto& rule : cand) {
        RuleEval e = eval_rule(rule, l2, r2);
        if (e.missing) any_missing = true;
        if (e.definite && e.outcome != Outcome::Unknown) definite.push_back(std::move(e));
    }
    if (!definite.empty()) {
        const RuleEval& best = definite[0];
        d.outcome = best.outcome; d.satisfied = best.satisfied; d.failed = best.failed; d.adaptations = best.adaptations; d.missing_evidence = best.missing_evidence;
        if (best.rule) { d.rule_id = best.rule->rule_id.value; d.rule_generation = best.rule->generation; }
    } else if (any_missing) { d.outcome = Outcome::InsufficientEvidence; }
    else { d.outcome = Outcome::Unknown; }
    d.provenance.push_back("counterfactual (derived) -- never authoritative");
    d.digest = d.compute_digest();
    d.explanation = explain_text(d);
    return d;
}

// ---------------------------------------------------------------------------
// Stats
// ---------------------------------------------------------------------------
CompatibilityRegistry::Stats CompatibilityRegistry::stats() const {
    std::lock_guard<std::mutex> lk(mutex_);
    Stats s;
    s.profiles = profiles_.size();
    s.rules = rules_.size();
    s.evidence = evidence_.size();
    s.decisions = decisions_.size();
    s.invalidations = invalidations_.size();
    s.dependencies = deps_.size();
    return s;
}

// ---------------------------------------------------------------------------
// Decision digest (deterministic, independent of free-form text)
// ---------------------------------------------------------------------------
Sha256::Digest CompatibilityDecision::compute_digest() const {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, left);
    Canon::put_uuid(r, 2, right);
    Canon::put_uint(r, 3, static_cast<std::uint64_t>(outcome));
    Canon::put_uuid(r, 4, rule_id);
    Canon::put_uint(r, 5, rule_generation.value);
    Canon::put_uuid(r, 6, policy_id);
    Canon::put_uint(r, 7, policy_generation.value);
    Canon::put_uint(r, 8, registry_generation.value);
    Canon::put_bool(r, 9, counterfactual);
    { Canon::Seq s; for (auto& c : satisfied) { Canon::Record ci = Canon::rec(); Canon::put_str(ci,1,c.dimension); Canon::put_str(ci,2,c.left); Canon::put_str(ci,3,c.right); Canon::put_bool(ci,4,c.satisfied); Canon::put_str(ci,5,c.note); s.push_back(Canon::mk_record(std::move(ci))); } Canon::put_seq(r,10,std::move(s)); }
    { Canon::Seq s; for (auto& c : failed) { Canon::Record ci = Canon::rec(); Canon::put_str(ci,1,c.dimension); Canon::put_str(ci,2,c.left); Canon::put_str(ci,3,c.right); Canon::put_bool(ci,4,c.satisfied); Canon::put_str(ci,5,c.note); s.push_back(Canon::mk_record(std::move(ci))); } Canon::put_seq(r,11,std::move(s)); }
    { Canon::Seq s; for (auto& a : adaptations) s.push_back(Canon::mk_str(a)); Canon::put_seq(r,12,std::move(s)); }
    { Canon::Seq s; for (auto& m : missing_evidence) s.push_back(Canon::mk_str(m)); Canon::put_seq(r,13,std::move(s)); }
    return canonical_fingerprint(Canon::mk_record(std::move(r)));
}

// ---------------------------------------------------------------------------
// Explanations (deterministic text and JSON)
// ---------------------------------------------------------------------------
std::string CompatibilityRegistry::explain_text(const CompatibilityDecision& d) const {
    std::ostringstream ss;
    ss << "Compatibility decision " << d.decision_id.to_string() << "\n";
    ss << "  left:  " << d.left.to_string() << "\n";
    ss << "  right: " << d.right.to_string() << "\n";
    ss << "  outcome: " << outcome_name(d.outcome) << "\n";
    if (!d.rule_id.is_zero()) ss << "  rule: " << d.rule_id.to_string() << " (generation " << d.rule_generation.value << ")\n";
    if (!d.policy_id.is_zero()) ss << "  policy: " << d.policy_id.to_string() << "\n";
    ss << "  registry generation: " << d.registry_generation.value << "\n";
    if (!d.satisfied.empty()) {
        ss << "  satisfied constraints:\n";
        for (auto& c : d.satisfied) ss << "    + " << c.dimension << " [" << c.left << " == " << c.right << "] : " << c.note << "\n";
    }
    if (!d.failed.empty()) {
        ss << "  failed constraints:\n";
        for (auto& c : d.failed) ss << "    - " << c.dimension << " : " << c.note << "\n";
    }
    if (!d.adaptations.empty()) {
        ss << "  required adaptations:\n";
        for (auto& a : d.adaptations) ss << "    * " << a << "\n";
    }
    if (!d.missing_evidence.empty()) {
        ss << "  missing evidence:\n";
        for (auto& m : d.missing_evidence) ss << "    ? " << m << "\n";
    }
    if (d.counterfactual) ss << "  NOTE: derived counterfactual; not authoritative\n";
    ss << "  digest: " << d.digest_hex();
    return ss.str();
}

std::string CompatibilityRegistry::explain_json(const CompatibilityDecision& d) const {
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, "decision");
    Canon::put_str(r, 2, d.decision_id.to_string());
    Canon::put_str(r, 3, outcome_name(d.outcome));
    Canon::put_str(r, 4, d.left.to_string());
    Canon::put_str(r, 5, d.right.to_string());
    if (!d.rule_id.is_zero()) Canon::put_str(r, 6, d.rule_id.to_string());
    { Canon::Seq s; for (auto& m : d.missing_evidence) s.push_back(Canon::mk_str(m)); Canon::put_seq(r, 7, std::move(s)); }
    { Canon::Seq s; for (auto& a : d.adaptations) s.push_back(Canon::mk_str(a)); Canon::put_seq(r, 8, std::move(s)); }
    { Canon::Seq s; for (auto& p : d.provenance) s.push_back(Canon::mk_str(p)); Canon::put_seq(r, 9, std::move(s)); }
    return canonical_to_json(Canon::mk_record(std::move(r)));
}

// ---------------------------------------------------------------------------
// Serialization helpers
// ---------------------------------------------------------------------------
static Canon enc_constraint(const Constraint& c) {
    Canon::Record r = Canon::rec();
    Canon::put_uint(r, 1, static_cast<std::uint64_t>(c.op));
    Canon::put_str(r, 2, c.field);
    Canon::put_str(r, 3, c.right_field);
    Canon::put(r, 4, c.expected);
    Canon::put(r, 5, c.expected2);
    { Canon::Seq s; for (auto& v : c.set) s.push_back(v); Canon::put_seq(r, 6, std::move(s)); }
    Canon::put_str(r, 7, c.note);
    return Canon::mk_record(std::move(r));
}

static Canon enc_constraint_item(const ConstraintItem& c) {
    Canon::Record r = Canon::rec();
    Canon::put_str(r, 1, c.dimension);
    Canon::put_str(r, 2, c.left);
    Canon::put_str(r, 3, c.right);
    Canon::put_bool(r, 4, c.satisfied);
    Canon::put_str(r, 5, c.note);
    return Canon::mk_record(std::move(r));
}

static Canon enc_profile(const ProfileRecord& p) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, p.id);
    Canon::put_uint(r, 2, static_cast<std::uint64_t>(p.kind));
    Canon::put_uint(r, 3, p.generation.value);
    Canon::put_record(r, 4, p.payload.as_record());
    { Canon::Seq s; for (auto& d : p.deps) s.push_back(Canon::mk_uuid(d)); Canon::put_seq(r, 5, std::move(s)); }
    Canon::put_bool(r, 6, p.active);
    Canon::put_bool(r, 7, p.superseded);
    Canon::put_str(r, 8, p.provenance);
    Canon::put_str(r, 9, p.fingerprint);
    return Canon::mk_record(std::move(r));
}

static Canon enc_rule(const CompatibilityRule& rule, bool active) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, rule.rule_id.value);
    Canon::put_uint(r, 2, rule.generation.value);
    Canon::put_str(r, 3, rule.domain);
    Canon::put_str(r, 4, rule.scope);
    Canon::put_int(r, 5, rule.priority);
    Canon::put_bool(r, 6, active);
    if (rule.left_kind) Canon::put_uint(r, 7, static_cast<std::uint64_t>(*rule.left_kind));
    if (rule.right_kind) Canon::put_uint(r, 8, static_cast<std::uint64_t>(*rule.right_kind));
    Canon::put_uint(r, 9, static_cast<std::uint64_t>(rule.kind));
    Canon::put_uint(r, 10, static_cast<std::uint64_t>(rule.outcome));
    { Canon::Seq s; for (auto& c : rule.required) s.push_back(enc_constraint(c)); Canon::put_seq(r, 11, std::move(s)); }
    { Canon::Seq s; for (auto& c : rule.any_of) s.push_back(enc_constraint(c)); Canon::put_seq(r, 12, std::move(s)); }
    { Canon::Seq s; for (auto& c : rule.incompatible_with) s.push_back(enc_constraint(c)); Canon::put_seq(r, 13, std::move(s)); }
    { Canon::Seq s; for (auto& c : rule.conditions) s.push_back(enc_constraint(c)); Canon::put_seq(r, 14, std::move(s)); }
    { Canon::Seq s; for (auto& a : rule.adaptations) s.push_back(Canon::mk_str(a)); Canon::put_seq(r, 15, std::move(s)); }
    Canon::put_str(r, 16, rule.provenance);
    return Canon::mk_record(std::move(r));
}

static Canon enc_evidence(const EvidenceRecord& e) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, e.id.value);
    Canon::put_uuid(r, 2, e.subject);
    Canon::put_str(r, 3, e.field);
    Canon::put(r, 4, e.value);   // any kind (as_record() dropped scalar values)
    Canon::put_str(r, 5, e.provenance);
    Canon::put_str(r, 6, e.source);
    Canon::put_uint(r, 7, e.source_generation.value);
    Canon::put_str(r, 8, e.observed_timestamp);
    Canon::put_uint(r, 9, static_cast<std::uint64_t>(e.kind));
    Canon::put_bool(r, 10, e.validated);
    Canon::put_str(r, 11, e.digest_hex);
    return Canon::mk_record(std::move(r));
}

static Canon enc_invalidation(const Invalidation& iv) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, iv.target);
    Canon::put_uint(r, 2, iv.generation.value);
    Canon::put_str(r, 3, iv.reason);
    Canon::put_str(r, 4, iv.fingerprint_before);
    return Canon::mk_record(std::move(r));
}

static Canon enc_decision(const CompatibilityDecision& d) {
    Canon::Record r = Canon::rec();
    Canon::put_uuid(r, 1, d.decision_id);
    Canon::put_uuid(r, 2, d.left);
    Canon::put_uuid(r, 3, d.right);
    Canon::put_uint(r, 4, static_cast<std::uint64_t>(d.outcome));
    Canon::put_uuid(r, 5, d.rule_id);
    Canon::put_uint(r, 6, d.rule_generation.value);
    Canon::put_uuid(r, 7, d.policy_id);
    Canon::put_uint(r, 8, d.policy_generation.value);
    { Canon::Seq s; for (auto& c : d.satisfied) s.push_back(enc_constraint_item(c)); Canon::put_seq(r, 9, std::move(s)); }
    { Canon::Seq s; for (auto& c : d.failed) s.push_back(enc_constraint_item(c)); Canon::put_seq(r, 10, std::move(s)); }
    { Canon::Seq s; for (auto& a : d.adaptations) s.push_back(Canon::mk_str(a)); Canon::put_seq(r, 11, std::move(s)); }
    { Canon::Seq s; for (auto& m : d.missing_evidence) s.push_back(Canon::mk_str(m)); Canon::put_seq(r, 12, std::move(s)); }
    { Canon::Seq s; for (auto& p : d.provenance) s.push_back(Canon::mk_str(p)); Canon::put_seq(r, 13, std::move(s)); }
    Canon::put_uint(r, 14, d.registry_generation.value);
    Canon::put_bool(r, 15, d.counterfactual);
    Canon::put_bytes(r, 16, std::string(reinterpret_cast<const char*>(d.digest.data()), d.digest.size()));
    Canon::put_str(r, 17, d.explanation);
    return Canon::mk_record(std::move(r));
}

std::vector<std::uint8_t> CompatibilityRegistry::snapshot() const {
    std::lock_guard<std::mutex> lk(mutex_);
    Canon::Record root = Canon::rec();
    Canon::put_uint(root, 1, registry_gen_);
    Canon::put_uuid(root, 2, policy_id_);
    // Sorted by identity: equal state gives equal bytes, whatever order it was built in.
    auto sorted = [](const auto& map) {
        std::vector<Uuid> ids;
        for (const auto& kv : map) ids.push_back(kv.first);
        std::sort(ids.begin(), ids.end());
        return ids;
    };
    { Canon::Seq s; for (const auto& id : sorted(profiles_)) for (const auto& p : profiles_.at(id)) s.push_back(enc_profile(p)); Canon::put_seq(root, 3, std::move(s)); }
    { Canon::Seq s; for (const auto& id : sorted(rules_)) { const RuleRecord& rr = rules_.at(id); s.push_back(enc_rule(rr.rule, rr.active)); } Canon::put_seq(root, 4, std::move(s)); }
    { Canon::Seq s; for (const auto& id : sorted(evidence_)) s.push_back(enc_evidence(evidence_.at(id))); Canon::put_seq(root, 5, std::move(s)); }
    { Canon::Seq s; for (const auto& iv : invalidations_) s.push_back(enc_invalidation(iv)); Canon::put_seq(root, 6, std::move(s)); }
    { Canon::Seq s; for (const auto& id : sorted(decisions_)) s.push_back(enc_decision(decisions_.at(id))); Canon::put_seq(root, 7, std::move(s)); }
    // Fields 8 to 10 are absent from snapshots of earlier versions.
    Canon::put_uint(root, 8, rule_gen_);
    Canon::put_uint(root, 9, policy_gen_);
    { Canon::Seq s; for (const auto& rr : rule_history_) s.push_back(enc_rule(rr.rule, false)); Canon::put_seq(root, 10, std::move(s)); }

    std::vector<std::uint8_t> payload = canonical_encode(Canon::mk_record(std::move(root)));
    Sha256::Digest chk = Sha256::compute(payload.data(), payload.size());

    std::vector<std::uint8_t> out;
    out.reserve(payload.size() + 38);
    const char magic[5] = { 'C','R','R','E','G' };
    out.insert(out.end(), magic, magic + 5);
    out.push_back(1); // container version
    out.insert(out.end(), payload.begin(), payload.end());
    out.insert(out.end(), chk.begin(), chk.end());
    return out;
}

// ---------------------------------------------------------------------------
// Deserialization helpers
// ---------------------------------------------------------------------------
// An enum value read from a snapshot must name a defined enumerator.
template <typename E>
static E checked_enum(const Canon* v, E last, const char* what) {
    const std::uint64_t raw = v->as_uint();
    if (raw > static_cast<std::uint64_t>(last)) {
        throw std::runtime_error(std::string("recover: invalid ") + what + " " + std::to_string(raw));
    }
    return static_cast<E>(raw);
}

// snapshot() writes every field below, so one that is absent or of another kind
// is damage, not a default.
static const Canon& need(const Canon& c, std::uint32_t tag, CanonKind kind) {
    const Canon* v = c.field(tag);
    if (!v || v->kind() != kind) throw std::runtime_error("recover: missing or malformed field " + std::to_string(tag));
    return *v;
}
static const Canon& need_any(const Canon& c, std::uint32_t tag) {
    const Canon* v = c.field(tag);
    if (!v) throw std::runtime_error("recover: missing field " + std::to_string(tag));
    return *v;
}
static Uuid need_uuid(const Canon& c, std::uint32_t tag) { return need(c, tag, CanonKind::Uuid).as_uuid(); }
static std::uint64_t need_uint(const Canon& c, std::uint32_t tag) { return need(c, tag, CanonKind::Uint).as_uint(); }
static bool need_bool(const Canon& c, std::uint32_t tag) { return need(c, tag, CanonKind::Bool).as_bool(); }
static const std::string& need_str(const Canon& c, std::uint32_t tag) { return need(c, tag, CanonKind::Str).as_string(); }
static const Canon::Seq& need_seq(const Canon& c, std::uint32_t tag) { return need(c, tag, CanonKind::Sequence).as_seq(); }
static std::vector<std::string> need_strings(const Canon& c, std::uint32_t tag) {
    std::vector<std::string> out;
    for (const auto& e : need_seq(c, tag)) {
        if (e.kind() != CanonKind::Str) throw std::runtime_error("recover: malformed list in field " + std::to_string(tag));
        out.push_back(e.as_string());
    }
    return out;
}

static Constraint dec_constraint(const Canon& c) {
    Constraint x;
    x.op = checked_enum(&need(c, 1, CanonKind::Uint), PredOp::Truthy, "predicate");
    x.field = need_str(c, 2);
    x.right_field = need_str(c, 3);
    x.expected = need_any(c, 4);
    x.expected2 = need_any(c, 5);
    x.set = need_seq(c, 6);
    x.note = need_str(c, 7);
    return x;
}

static ConstraintItem dec_constraint_item(const Canon& c) {
    return ConstraintItem{need_str(c, 1), need_str(c, 2), need_str(c, 3), need_bool(c, 4), need_str(c, 5)};
}

static ProfileRecord dec_profile(const Canon& c) {
    ProfileRecord p;
    p.id = need_uuid(c, 1);
    p.kind = checked_enum(&need(c, 2, CanonKind::Uint), ProfileKind::CapabilitySet, "profile kind");
    p.generation.value = need_uint(c, 3);
    p.payload = need(c, 4, CanonKind::Record);
    for (const auto& e : need_seq(c, 5)) {
        if (e.kind() != CanonKind::Uuid) throw std::runtime_error("recover: malformed dependency");
        p.deps.push_back(e.as_uuid());
    }
    p.active = need_bool(c, 6);
    p.superseded = need_bool(c, 7);
    p.provenance = need_str(c, 8);
    p.fingerprint = need_str(c, 9);
    return p;
}

static RuleRecord dec_rule(const Canon& c) {
    RuleRecord rr;
    CompatibilityRule& rule = rr.rule;
    rule.rule_id = CompatibilityRuleId(need_uuid(c, 1));
    rule.generation.value = need_uint(c, 2);
    if (rule.generation.value == 0) throw std::runtime_error("recover: impossible rule generation");
    rule.domain = need_str(c, 3);
    rule.scope = need_str(c, 4);
    const std::int64_t priority = need(c, 5, CanonKind::Int).as_int();
    if (priority < std::numeric_limits<int>::min() || priority > std::numeric_limits<int>::max()) throw std::runtime_error("recover: rule priority out of range");
    rule.priority = static_cast<int>(priority);
    rr.active = rule.active = need_bool(c, 6);
    rr.superseded = !rr.active;
    // The two kinds are written only when the rule is limited to them.
    if (c.field(7)) rule.left_kind = checked_enum(&need(c, 7, CanonKind::Uint), ProfileKind::CapabilitySet, "profile kind");
    if (c.field(8)) rule.right_kind = checked_enum(&need(c, 8, CanonKind::Uint), ProfileKind::CapabilitySet, "profile kind");
    rule.kind = checked_enum(&need(c, 9, CanonKind::Uint), RuleKind::PolicyOverride, "rule kind");
    rule.outcome = checked_enum(&need(c, 10, CanonKind::Uint), Outcome::InsufficientEvidence, "outcome");
    for (const auto& e : need_seq(c, 11)) rule.required.push_back(dec_constraint(e));
    for (const auto& e : need_seq(c, 12)) rule.any_of.push_back(dec_constraint(e));
    for (const auto& e : need_seq(c, 13)) rule.incompatible_with.push_back(dec_constraint(e));
    for (const auto& e : need_seq(c, 14)) rule.conditions.push_back(dec_constraint(e));
    rule.adaptations = need_strings(c, 15);
    rule.provenance = need_str(c, 16);
    return rr;
}

static EvidenceRecord dec_evidence(const Canon& c) {
    EvidenceRecord e;
    e.id = EvidenceId(need_uuid(c, 1));
    e.subject = need_uuid(c, 2);
    e.field = need_str(c, 3);
    e.value = need_any(c, 4);
    e.provenance = need_str(c, 5);
    e.source = need_str(c, 6);
    e.source_generation.value = need_uint(c, 7);
    e.observed_timestamp = need_str(c, 8);
    e.kind = checked_enum(&need(c, 9, CanonKind::Uint), EvidenceKind::Unavailable, "evidence kind");
    e.validated = need_bool(c, 10);
    e.digest_hex = need_str(c, 11);
    return e;
}

static Invalidation dec_invalidation(const Canon& c) {
    return Invalidation{need_uuid(c, 1), Generation{need_uint(c, 2)}, need_str(c, 3), need_str(c, 4)};
}

static CompatibilityDecision dec_decision(const Canon& c) {
    CompatibilityDecision d;
    d.decision_id = need_uuid(c, 1);
    d.left = need_uuid(c, 2);
    d.right = need_uuid(c, 3);
    d.outcome = checked_enum(&need(c, 4, CanonKind::Uint), Outcome::InsufficientEvidence, "outcome");
    d.rule_id = need_uuid(c, 5);
    d.rule_generation.value = need_uint(c, 6);
    d.policy_id = need_uuid(c, 7);
    d.policy_generation.value = need_uint(c, 8);
    for (const auto& e : need_seq(c, 9)) d.satisfied.push_back(dec_constraint_item(e));
    for (const auto& e : need_seq(c, 10)) d.failed.push_back(dec_constraint_item(e));
    d.adaptations = need_strings(c, 11);
    d.missing_evidence = need_strings(c, 12);
    d.provenance = need_strings(c, 13);
    d.registry_generation.value = need_uint(c, 14);
    d.counterfactual = need_bool(c, 15);
    const std::string& digest = need(c, 16, CanonKind::Bytes).as_string();
    d.digest = d.compute_digest();
    if (digest.size() != d.digest.size() || std::memcmp(digest.data(), d.digest.data(), digest.size()) != 0) throw std::runtime_error("recover: decision digest mismatch (corruption)");
    // Earlier versions gave EXACT decisions and those about an absent profile no identity.
    if (d.decision_id.is_zero()) d.decision_id = decision_identity(d.left, d.right, d.registry_generation.value, false, d.policy_id);
    if (c.field(17)) d.explanation = need_str(c, 17);
    return d;
}

std::unique_ptr<CompatibilityRegistry> CompatibilityRegistry::recover(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 5 + 1 + 32) throw std::runtime_error("recover: buffer too small");
    const char magic[5] = { 'C','R','R','E','G' };
    if (std::memcmp(bytes.data(), magic, 5) != 0) throw std::runtime_error("recover: bad container magic");
    if (bytes[5] != 1) throw std::runtime_error("recover: unsupported container version");
    const std::size_t payloadSize = bytes.size() - 5 - 1 - 32;
    std::span<const std::uint8_t> payload = bytes.subspan(5 + 1, payloadSize);
    std::span<const std::uint8_t> storedChk = bytes.subspan(5 + 1 + payloadSize, 32);
    Sha256::Digest recompute = Sha256::compute(payload.data(), payload.size());
    if (std::memcmp(recompute.data(), storedChk.data(), 32) != 0) throw std::runtime_error("recover: checksum mismatch (corruption)");

    Canon doc = canonical_decode(payload);
    if (doc.kind() != CanonKind::Record) throw std::runtime_error("recover: payload not a record");
    auto reg = std::make_unique<CompatibilityRegistry>();
    reg->registry_gen_ = need_uint(doc, 1);
    reg->policy_id_ = need_uuid(doc, 2);
    for (const auto& e : need_seq(doc, 3)) {
        ProfileRecord p = dec_profile(e);
        // verify fingerprint integrity
        if (canonical_fingerprint_hex(p.payload) != p.fingerprint) throw std::runtime_error("recover: profile fingerprint mismatch (corruption)");
        reg->profiles_[p.id].push_back(std::move(p));
    }
    // Each profile's history must carry strictly increasing generations from 1,
    // and only the newest of them can be active.
    for (const auto& [id, hist] : reg->profiles_) {
        std::uint64_t prev = 0;
        for (const auto& p : hist) {
            if (p.generation.value <= prev) throw std::runtime_error("recover: impossible profile generation for " + id.to_string());
            if (p.active && &p != &hist.back()) throw std::runtime_error("recover: superseded profile generation is active for " + id.to_string());
            prev = p.generation.value;
        }
    }
    // Every mutation advances the registry, so it is never behind what it holds.
    if (reg->registry_gen_ < need_seq(doc, 3).size() || reg->registry_gen_ < need_seq(doc, 4).size()) throw std::runtime_error("recover: impossible registry generation");
    // rebuild dependency edges
    for (auto& [id, hist] : reg->profiles_) { for (auto& p : hist) reg->add_dependency(id, p.deps); }
    for (const auto& e : need_seq(doc, 4)) {
        RuleRecord rr = dec_rule(e);
        reg->rule_gen_ = std::max(reg->rule_gen_, rr.rule.generation.value);
        const Uuid id = rr.rule.rule_id;
        if (!reg->rules_.emplace(id, std::move(rr)).second) throw std::runtime_error("recover: duplicate rule " + id.to_string());
    }
    for (const auto& e : need_seq(doc, 5)) {
        EvidenceRecord ev = dec_evidence(e);
        if (!ev.source.empty()) {
            std::uint64_t& newest = reg->source_generation_[ev.source];
            newest = std::max(newest, ev.source_generation.value);
        }
        const Uuid id = ev.id;
        if (!reg->evidence_.emplace(id, std::move(ev)).second) throw std::runtime_error("recover: duplicate evidence " + id.to_string());
    }
    for (const auto& e : need_seq(doc, 6)) reg->invalidations_.push_back(dec_invalidation(e));
    for (const auto& e : need_seq(doc, 7)) {
        CompatibilityDecision d = dec_decision(e);
        if (d.registry_generation.value > reg->registry_gen_) throw std::runtime_error("recover: decision is ahead of the registry generation");
        if (!doc.field(8) && d.explanation.empty()) d.explanation = reg->explain_text(d);
        const Uuid id = d.decision_id;
        if (!reg->decisions_.emplace(id, std::move(d)).second) throw std::runtime_error("recover: duplicate decision " + id.to_string());
    }
    if (doc.field(8)) {
        reg->rule_gen_ = need_uint(doc, 8);
        reg->policy_gen_ = need_uint(doc, 9);
        for (const auto& e : need_seq(doc, 10)) reg->rule_history_.push_back(dec_rule(e));
    }
    if (reg->has_cycle()) throw std::runtime_error("recover: dependency cycle in snapshot");
    return reg;
}

// Writes and flushes a file next to the target and renames it over the target:
// a save that fails or is interrupted leaves the previous snapshot intact.
bool CompatibilityRegistry::save(const std::string& path) const {
    const std::vector<std::uint8_t> bytes = snapshot();
    static std::atomic<unsigned> counter{0};
#ifdef _WIN32
    const unsigned long pid = ::GetCurrentProcessId();
#else
    const unsigned long pid = 0;
#endif
    const std::string tmp = path + "." + std::to_string(pid) + "-" + std::to_string(++counter) + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size() && std::fflush(f) == 0;
#ifdef _WIN32
    ok = ok && ::_commit(::_fileno(f)) == 0;
#endif
    ok = std::fclose(f) == 0 && ok;
#ifdef _WIN32
    bool replaced = false;
    for (int i = 0; ok && !replaced && i < 200; ++i) {
        replaced = ::MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
        const unsigned long e = replaced ? 0 : ::GetLastError();
        if (!replaced && e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION) break;
        if (!replaced) ::Sleep(10);   // a reader has the previous snapshot open
    }
    ok = replaced;
#else
    ok = ok && std::rename(tmp.c_str(), path.c_str()) == 0;
#endif
    if (!ok) std::remove(tmp.c_str());
    return ok;
}

std::unique_ptr<CompatibilityRegistry> CompatibilityRegistry::load(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("load: cannot open " + path);
    std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (f.bad()) throw std::runtime_error("load: cannot read " + path);
    return recover(bytes);
}

// ---------------------------------------------------------------------------
// Matrix evaluation
// ---------------------------------------------------------------------------
MatrixResult CompatibilityRegistry::matrix(std::vector<Uuid> lefts, std::vector<Uuid> rights) const {
    std::lock_guard<std::mutex> lk(mutex_);
    MatrixResult mr;
    for (const auto& lft : lefts) {
        for (const auto& rgt : rights) {
            CompatibilityDecision d = evaluate_locked(lft, rgt, false);
            MatrixCell cell; cell.left = lft; cell.right = rgt; cell.outcome = d.outcome; cell.reason = outcome_name(d.outcome);
            mr.cells.push_back(std::move(cell));
            switch (d.outcome) {
                case Outcome::Exact: mr.exact++; break;
                case Outcome::Compatible: mr.compatible++; break;
                case Outcome::CompatibleWithAdaptation: mr.compatible_with_adaptation++; break;
                case Outcome::Conditional: mr.conditional++; break;
                case Outcome::Incompatible: mr.incompatible++; break;
                case Outcome::Unknown: mr.unknown++; break;
                case Outcome::InsufficientEvidence: mr.insufficient_evidence++; break;
            }
            mr.reason_counts[outcome_name(d.outcome)]++;
        }
    }
    return mr;
}

} // namespace compat
