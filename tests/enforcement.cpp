// Contract tests: what the documentation promises has to hold where it is
// enforced. Runs every case, or one with --only <case>.
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include "testutil.hpp"
#include "compat/compat.hpp"
#include "compat/net.hpp"
#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>
#pragma comment(lib, "ws2_32.lib")
using namespace compat;

namespace {

struct Case { const char* name; void (*run)(); };
std::vector<Case>& cases() { static std::vector<Case> c; return c; }
struct Reg { Reg(const char* n, void (*f)()) { cases().push_back({n, f}); } };
#define CASE(name) static void name(); static Reg reg_##name(#name, name); static void name()

Canon record(std::vector<std::pair<std::uint32_t, Canon>> fields) { return Canon::mk_record(std::move(fields)); }
Canon str(const char* s) { return Canon::mk_str(s); }

Canon kernel(const char* cc, const char* dtype = "f16") { return record({{kernf::ComputeCapability, str(cc)}, {kernf::Dtype, str(dtype)}, {kernf::Architecture, str("sm")}}); }
Canon device(const char* cc, std::uint64_t memory = 32) { return record({{devf::ComputeCapability, str(cc)}, {devf::TotalMemory, Canon::mk_uint(memory)}, {devf::Architecture, str("gpu")}}); }

Constraint constraint(PredOp op, const char* field, const char* right = "", Canon expected = Canon()) {
    Constraint c;
    c.op = op;
    c.field = field;
    c.right_field = right;
    c.expected = std::move(expected);
    return c;
}

CompatibilityRule rule(std::vector<Constraint> required = {}, Outcome outcome = Outcome::Compatible) {
    CompatibilityRule r;
    r.rule_id = CompatibilityRuleId::genseed();
    r.scope = "pair";
    r.required = std::move(required);
    r.outcome = outcome;
    return r;
}

// The decision of a registry with one kernel, one device and one rule.
CompatibilityDecision decide(Canon k, Canon d, const CompatibilityRule& r) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Kernel, std::move(k));
    const ProfileId b = reg.register_profile(ProfileKind::Device, std::move(d));
    reg.register_rule(r);
    return reg.evaluate_pair(a.value, b.value);
}

template <class F> bool throws(F f) {
    try { f(); return false; } catch (const std::exception&) { return true; }
}

Canon nested(std::size_t depth) {
    Canon c = Canon::mk_uint(1);
    for (std::size_t i = 0; i < depth; ++i) c = record({{1, c}});
    return c;
}

std::vector<std::uint8_t> rewrap(const std::vector<std::uint8_t>& snap, const std::function<void(Canon::Record&)>& mutate) {
    Canon::Record root = canonical_decode(std::span<const std::uint8_t>(snap.data() + 6, snap.size() - 6 - 32)).as_record();
    mutate(root);
    const std::vector<std::uint8_t> pl = canonical_encode(Canon::mk_record(std::move(root)));
    const Sha256::Digest chk = Sha256::compute(pl.data(), pl.size());
    std::vector<std::uint8_t> out(snap.begin(), snap.begin() + 6);
    out.insert(out.end(), pl.begin(), pl.end());
    out.insert(out.end(), chk.begin(), chk.end());
    return out;
}

// Applies `f` to the first record of the list in field `list`.
void in_first(Canon::Record& root, std::uint32_t list, const std::function<void(Canon::Record&)>& f) {
    for (auto& [tag, v] : root) {
        if (tag != list) continue;
        Canon::Seq s = v.as_seq();
        Canon::Record item = s.at(0).as_record();
        f(item);
        s[0] = Canon::mk_record(std::move(item));
        v = Canon::mk_seq(std::move(s));
    }
}

// ---- evaluation ---------------------------------------------------------------

CASE(exact_needs_the_same_kind) {
    CompatibilityRegistry reg;
    const Canon same = record({{3, str("x")}, {4, str("y")}});
    const ProfileId k = reg.register_profile(ProfileKind::Kernel, same);
    const ProfileId d = reg.register_profile(ProfileKind::Device, same);
    const ProfileId d2 = reg.register_profile(ProfileKind::Device, same);
    CHECK(reg.evaluate_pair(k.value, d.value).outcome == Outcome::Unknown);
    CHECK(reg.evaluate_pair(d.value, d2.value).outcome == Outcome::Exact);
}

CASE(every_decision_can_be_replayed) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    const ProfileId b = reg.register_profile(ProfileKind::Device, device("9.0"));
    const CompatibilityDecision exact = reg.evaluate_pair(a.value, a.value);
    const CompatibilityDecision other = reg.evaluate_pair(b.value, b.value);
    const CompatibilityDecision absent = reg.evaluate_pair(a.value, Uuid::genseed());
    CHECK(!exact.decision_id.is_zero() && !absent.decision_id.is_zero());
    CHECK(exact.decision_id != other.decision_id);
    for (const auto* d : {&exact, &other, &absent}) {
        const auto r = reg.replay_decision(CompatibilityDecisionId(d->decision_id));
        CHECK(r && r->left == d->left && r->right == d->right && r->digest == d->digest && r->outcome == d->outcome);
        CHECK(!d->explanation.empty());
    }
    CHECK(!reg.find_decision(CompatibilityDecisionId()));
}

CASE(a_requirement_does_not_replace_the_pair_decision) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    const ProfileId b = reg.register_profile(ProfileKind::Device, device("9.0"));
    const CompatibilityDecision pair = reg.evaluate_pair(a.value, b.value);
    const CompatibilityDecision req = reg.evaluate_requirement(a.value, b.value);
    CHECK(pair.decision_id != req.decision_id);
    CHECK(reg.replay_decision(CompatibilityDecisionId(pair.decision_id)).has_value());
    CHECK(reg.replay_decision(CompatibilityDecisionId(req.decision_id)).has_value());
}

CASE(versions_compare_every_component) {
    const CompatibilityRule le = rule({constraint(PredOp::VersionLe, "compute_capability", "compute_capability")});
    CHECK(decide(kernel("12.9.1"), device("12.4"), le).outcome == Outcome::Unknown);
    CHECK(decide(kernel("12.4.2"), device("12.4.1"), le).outcome == Outcome::Unknown);
    CHECK(decide(kernel("1.10-rc2"), device("1.11"), le).outcome == Outcome::Compatible);   // not 1.102
    CHECK(decide(kernel("12.4.1"), device("12.4.1"), le).outcome == Outcome::Compatible);
    CHECK(decide(kernel("12"), device("12.0"), le).outcome == Outcome::Compatible);
    CHECK(decide(kernel("v11.8"), device("12.0"), le).outcome == Outcome::Compatible);
    CHECK(decide(kernel("none"), device("12.0"), le).outcome == Outcome::Unknown);           // no version at all
}

CASE(an_unobserved_value_stays_unknown) {
    const CompatibilityRule ge = rule({constraint(PredOp::VersionGe, "compute_capability", "compute_capability")});
    const CompatibilityDecision v = decide(kernel("12.0"), device(""), ge);
    CHECK(v.outcome == Outcome::InsufficientEvidence);
    CHECK(v.missing_evidence == std::vector<std::string>{"compute_capability"});
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Kernel, kernel("12.0", ""));
    const ProfileId b = reg.register_profile(ProfileKind::Kernel, kernel("9.0", ""));
    reg.register_rule(rule({constraint(PredOp::Eq, "dtype", "dtype")}));
    CHECK(reg.evaluate_pair(a.value, b.value).outcome == Outcome::InsufficientEvidence);
}

CASE(an_unchecked_incompatibility_is_not_compatible) {
    CompatibilityRule r = rule({constraint(PredOp::VersionLe, "compute_capability", "compute_capability")});
    r.incompatible_with.push_back(constraint(PredOp::Eq, "abi", "", str("legacy")));
    const CompatibilityDecision d = decide(kernel("12.0"), device("12.0"), r);
    CHECK(d.outcome == Outcome::InsufficientEvidence);
    CHECK(d.missing_evidence == std::vector<std::string>{"abi"});
}

CASE(a_condition_without_evidence_is_not_conditional) {
    CompatibilityRule r = rule();
    r.kind = RuleKind::Conditional;
    r.conditions.push_back(constraint(PredOp::Eq, "layout", "", str("aos")));
    CHECK(decide(kernel("12.0"), device("12.0"), r).outcome == Outcome::InsufficientEvidence);
    r.conditions.push_back(constraint(PredOp::Eq, "dtype", "", str("f32")));   // known to be unmet
    CHECK(decide(kernel("12.0"), device("12.0"), r).outcome == Outcome::Conditional);
}

CASE(missing_fields_are_named) {
    CompatibilityRule any = rule();
    any.any_of = {constraint(PredOp::Eq, "layout", "", str("aos")), constraint(PredOp::Eq, "abi", "", str("cuda"))};
    const CompatibilityDecision d = decide(kernel("12.0"), device("12.0"), any);
    CHECK(d.outcome == Outcome::InsufficientEvidence);
    CHECK((d.missing_evidence == std::vector<std::string>{"layout", "abi"}));
    const CompatibilityDecision r = decide(kernel("12.0"), device("12.0"), rule({constraint(PredOp::VersionLe, "compute_capability", "driver_min")}));
    CHECK(r.missing_evidence == std::vector<std::string>{"driver_min"});
}

CASE(minimum_and_maximum_compare_with_the_other_side) {
    auto two = [](std::uint64_t left, std::uint64_t right, Constraint c) {
        CompatibilityRegistry reg;
        const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0", left));
        const ProfileId b = reg.register_profile(ProfileKind::Device, device("9.0", right));
        reg.register_rule(rule({std::move(c)}));
        return reg.evaluate_pair(a.value, b.value).outcome;
    };
    CHECK(two(32, 16, constraint(PredOp::Min, "total_memory", "total_memory")) == Outcome::Compatible);
    CHECK(two(16, 32, constraint(PredOp::Min, "total_memory", "total_memory")) == Outcome::Unknown);
    CHECK(two(16, 32, constraint(PredOp::Max, "total_memory", "total_memory")) == Outcome::Compatible);
    const std::uint64_t big = std::uint64_t{1} << 53;   // where a double stops telling neighbours apart
    CHECK(two(big + 1, 1, constraint(PredOp::Max, "total_memory", "", Canon::mk_uint(big))) == Outcome::Unknown);
    CHECK(two(big, 1, constraint(PredOp::Min, "total_memory", "", Canon::mk_uint(big + 1))) == Outcome::Unknown);
    CHECK(two(5, 1, constraint(PredOp::Min, "total_memory", "", Canon::mk_int(-1))) == Outcome::Compatible);
}

CASE(a_rule_never_proves_exact) {
    CHECK(decide(kernel("12.0"), device("12.0"), rule({}, Outcome::Exact)).outcome == Outcome::Compatible);
}

CASE(an_incompatible_decision_states_its_reason) {
    CompatibilityRule r = rule();
    r.incompatible_with.push_back(constraint(PredOp::VersionGt, "compute_capability", "compute_capability"));
    const CompatibilityDecision d = decide(kernel("13.0"), device("12.0"), r);
    CHECK(d.outcome == Outcome::Incompatible);
    CHECK(d.failed.size() == 1 && !d.failed[0].note.empty());
}

CASE(the_policy_generation_is_recorded) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    reg.set_policy(PolicyId::genseed());
    const auto first = reg.evaluate_pair(a.value, a.value).policy_generation.value;
    reg.set_policy(PolicyId::genseed());
    CHECK(first == 1);
    CHECK(reg.evaluate_pair(a.value, a.value).policy_generation.value == 2);
    CHECK(CompatibilityRegistry::recover(reg.snapshot())->evaluate_pair(a.value, a.value).policy_generation.value == 2);
}

// ---- rules --------------------------------------------------------------------

CASE(rules_without_an_identity_do_not_replace_each_other) {
    CompatibilityRegistry reg;
    CompatibilityRule r;   // as in EXAMPLES.md: no id, no scope
    r.outcome = Outcome::Compatible;
    const CompatibilityRuleId a = reg.register_rule(r);
    const CompatibilityRuleId b = reg.register_rule(r);
    CHECK(!a.is_zero() && a != b);
    CHECK(reg.active_rules().size() == 2);
    const ProfileId k = reg.register_profile(ProfileKind::Kernel, kernel("12.0"));
    const ProfileId d = reg.register_profile(ProfileKind::Device, device("12.0"));
    CHECK(reg.evaluate_pair(k.value, d.value).outcome == Outcome::Compatible);
}

CASE(a_rule_generation_does_not_go_back) {
    CompatibilityRegistry reg;
    CompatibilityRule r = rule();
    r.generation = Generation{5};
    reg.register_rule(r);
    r.generation = Generation{2};
    reg.register_rule(r);
    CHECK(reg.active_rules().size() == 1 && reg.active_rules()[0].generation.value == 6);
}

CASE(an_inactive_rule_does_not_govern) {
    CompatibilityRule r = rule();
    r.active = false;
    CHECK(decide(kernel("12.0"), device("12.0"), r).outcome == Outcome::Unknown);
}

CASE(superseded_rules_stay_in_history) {
    CompatibilityRegistry reg;
    CompatibilityRule r = rule();
    r.provenance = "first";
    const CompatibilityRuleId id = reg.register_rule(r);
    r.provenance = "second";
    CHECK(reg.supersede_rule(id, r));
    const auto back = CompatibilityRegistry::recover(reg.snapshot());
    const std::vector<const CompatibilityRegistry*> both = {&reg, back.get()};
    for (const CompatibilityRegistry* g : both) {
        const std::vector<RuleRecord> h = g->rule_history(id);
        CHECK(h.size() == 2);
        if (h.size() != 2) continue;
        CHECK(h[0].rule.provenance == "first" && h[0].superseded && !h[0].active);
        CHECK(h[1].rule.provenance == "second" && h[1].active);
        CHECK(h[0].rule.generation.value < h[1].rule.generation.value);
    }
}

// ---- profiles and dependencies ---------------------------------------------------

CASE(a_profile_cannot_depend_on_itself) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    CHECK(throws([&] { reg.supersede_profile(ProfileKind::Device, a.value, device("12.1"), {a.value}); }));
    CHECK(reg.history_of(a.value).size() == 1);
}

CASE(a_long_dependency_chain_is_followed) {
    CompatibilityRegistry reg;
    const std::size_t n = 50000;
    std::vector<Uuid> ids;
    for (std::size_t i = 0; i <= n; ++i) ids.push_back(Uuid::generate_v4(i + 1, 7));
    auto add = [&](std::size_t i, Uuid dep) {
        ProfileRecord p;
        p.kind = ProfileKind::Device;
        p.id = ids[i];
        p.payload = record({{1, Canon::mk_uint(i)}});
        p.deps = {dep};
        reg.register_profile(p);
    };
    for (std::size_t i = 0; i < n; ++i) add(i, ids[i + 1]);
    CHECK(!reg.has_cycle());
    CHECK(throws([&] { add(n, ids[0]); }));
    CHECK(CompatibilityRegistry::recover(reg.snapshot())->stats().profiles == n);
}

CASE(a_registered_record_is_the_active_one) {
    CompatibilityRegistry reg;
    ProfileRecord p;
    p.kind = ProfileKind::Device;
    p.payload = device("12.0");
    p.active = false;
    p.superseded = true;
    const ProfileId a = reg.register_profile(p);
    p.payload = device("9.0");
    const ProfileId b = reg.register_profile(p);
    CHECK(!a.is_zero() && a != b);   // two records without an identity are two profiles
    CHECK(reg.find_profile(a.value) && !reg.find_profile(a.value)->superseded);
}

CASE(what_is_registered_can_be_recovered) {
    CompatibilityRegistry reg;
    CHECK(throws([&] { reg.register_profile(ProfileKind::Device, str("not a record")); }));
    CHECK(throws([&] { reg.register_profile(static_cast<ProfileKind>(99), device("12.0")); }));
    CHECK(throws([&] { reg.register_profile(ProfileKind::Device, nested(126)); }));
    CompatibilityRule bad = rule();
    bad.kind = static_cast<RuleKind>(99);
    CHECK(throws([&] { reg.register_rule(bad); }));
    CHECK(throws([&] { reg.register_rule(rule({constraint(PredOp::Eq, "dtype", "", nested(123))})); }));
    const ProfileId deep = reg.register_profile(ProfileKind::Device, nested(125));
    CompatibilityRule most = rule();
    most.required.push_back(constraint(PredOp::InSet, "dtype"));
    most.required[0].set.push_back(nested(122));
    reg.register_rule(most);
    std::unique_ptr<CompatibilityRegistry> back;
    CHECK(!throws([&] { back = CompatibilityRegistry::recover(reg.snapshot()); }));
    CHECK(back && back->find_profile(deep.value));
}

CASE(a_changed_kind_is_a_new_generation) {
    CompatibilityRegistry reg;
    const Canon same = record({{4, str("12.0")}});
    const ProfileId a = reg.register_profile(ProfileKind::Kernel, same);
    reg.supersede_profile(ProfileKind::Device, a.value, same);
    CHECK(reg.find_profile(a.value)->kind == ProfileKind::Device);
    CHECK(reg.history_of(a.value).size() == 2);
}

CASE(an_invalidation_is_recorded_once_with_its_reason) {
    CompatibilityRegistry reg;
    const ProfileId k = reg.register_profile(ProfileKind::Kernel, kernel("12.0"));
    const ProfileId g = reg.register_profile(ProfileKind::Graph, record({{1, str("g")}}), {k.value});
    reg.invalidate_profile(k.value, "withdrawn");
    reg.propagate_invalidation(k.value);
    CHECK(!reg.find_profile(g.value));
    CHECK(reg.stats().invalidations == 2);
}

// ---- counterfactual ----------------------------------------------------------------

CASE(a_counterfactual_applies_its_edits) {
    CompatibilityRegistry reg;
    const Canon req = record({{1, Canon::mk_bool(false)}, {3, Canon::mk_bool(true)}});
    const ProfileId m = reg.register_profile(ProfileKind::Model, record({{modelf::Dtype, str("f16")}, {modelf::ExecutionReq, req}}));
    const ProfileId d = reg.register_profile(ProfileKind::Device, record({{devf::ComputeCapability, str("12.0")}}));
    reg.register_rule(rule({constraint(PredOp::Truthy, "execution_req.compute_capability"), constraint(PredOp::Truthy, "execution_req.graph_support")}));
    CHECK(reg.evaluate_pair(m.value, d.value).outcome == Outcome::Unknown);
    CHECK(reg.counterfactual_pair(m.value, d.value, {{"execution_req.compute_capability", Canon::mk_bool(true)}}).outcome == Outcome::Compatible);

    CompatibilityRule mem = rule({constraint(PredOp::Truthy, "dtype_unknown")});
    CompatibilityRegistry r2;
    const ProfileId k = r2.register_profile(ProfileKind::Kernel, record({{kernf::Dtype, str("f16")}}));
    const ProfileId e = r2.register_profile(ProfileKind::Device, record({{devf::Vendor, str("v")}}));
    r2.register_rule(rule({constraint(PredOp::Eq, "layout", "", str("aos"))}));
    CHECK(r2.counterfactual_pair(k.value, e.value, {{"layout", str("aos")}}).outcome == Outcome::Compatible);   // not stated before the edit
    const CompatibilityDecision none = r2.counterfactual_pair(k.value, e.value, {{"layout", str("aos")}, {"no_such_field", str("x")}});
    CHECK(none.outcome == Outcome::Unknown && none.missing_evidence == std::vector<std::string>{"no_such_field"});
}

CASE(a_counterfactual_can_be_exact) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    const ProfileId b = reg.register_profile(ProfileKind::Device, device("9.0"));
    const CompatibilityDecision d = reg.counterfactual_pair(a.value, b.value, {{"compute_capability", str("12.0")}});
    CHECK(d.outcome == Outcome::Exact && d.counterfactual);
    CHECK(reg.evaluate_pair(a.value, b.value).outcome == Outcome::Unknown);
}

// ---- evidence and persistence --------------------------------------------------------

CASE(recorded_evidence_is_not_edited) {
    CompatibilityRegistry reg;
    EvidenceRecord e;
    e.id = EvidenceId::genseed();
    e.field = "compute_capability";
    e.value = str("12.0");
    e.source = "probe";
    e.source_generation = Generation{2};
    CHECK(reg.register_evidence(e));
    CHECK(reg.register_evidence(e));   // the same record again
    EvidenceRecord other = e;
    other.value = str("9.0");
    CHECK(!reg.register_evidence(other));
    other.source = "another";
    other.source_generation = Generation{9};
    CHECK(!reg.register_evidence(other));
    CHECK(reg.find_evidence(e.id)->value.as_string() == "12.0");
    other.source = "probe";
    other.source_generation = Generation{3};
    CHECK(reg.register_evidence(other));
    CHECK(reg.find_evidence(e.id)->value.as_string() == "9.0");
    CHECK(reg.source_generation("probe").value == 3 && reg.source_generation("another").value == 0);
    EvidenceRecord anonymous;
    anonymous.field = "a";
    reg.register_evidence(anonymous);
    anonymous.field = "b";
    reg.register_evidence(anonymous);
    CHECK(reg.stats().evidence == 3);
}

CASE(a_snapshot_reproduces_the_registry) {
    CompatibilityRegistry reg;
    std::vector<ProfileId> p;
    for (int i = 0; i < 40; ++i) p.push_back(reg.register_profile(ProfileKind::Device, device("12.0", static_cast<std::uint64_t>(i))));
    for (int i = 0; i < 20; ++i) reg.register_rule(rule());
    const CompatibilityDecision d = reg.evaluate_pair(p[0].value, p[1].value);
    const std::vector<std::uint8_t> snap = reg.snapshot();
    const auto back = CompatibilityRegistry::recover(snap);
    CHECK(back->snapshot() == snap);
    const auto r = back->replay_decision(CompatibilityDecisionId(d.decision_id));
    CHECK(r && r->digest == d.digest && r->explanation == d.explanation);
    const CompatibilityRule next = rule();
    reg.register_rule(next);
    back->register_rule(next);
    CHECK(back->snapshot() == reg.snapshot());   // both go on from the same generations
}

CASE(damaged_snapshots_are_refused) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    const ProfileId b = reg.register_profile(ProfileKind::Device, device("9.0"));
    reg.register_rule(rule({constraint(PredOp::Eq, "vendor", "", str("x"))}));
    reg.evaluate_pair(a.value, b.value);
    const std::vector<std::uint8_t> snap = reg.snapshot();
    auto refused = [&](const std::function<void(Canon::Record&)>& f) { return throws([&] { CompatibilityRegistry::recover(rewrap(snap, f)); }); };
    auto drop = [](std::uint32_t tag) { return [tag](Canon::Record& r) { std::erase_if(r, [&](const auto& f) { return f.first == tag; }); }; };
    auto set = [](std::uint32_t tag, Canon v) { return [tag, v](Canon::Record& r) { for (auto& f : r) if (f.first == tag) f.second = v; }; };
    CHECK(!refused([](Canon::Record&) {}));
    CHECK(refused([&](Canon::Record& r) { in_first(r, 3, drop(9)); }));                                                // no fingerprint
    CHECK(refused([&](Canon::Record& r) { in_first(r, 3, drop(1)); }));                                                // no identity
    CHECK(refused([&](Canon::Record& r) { in_first(r, 4, set(11, Canon::mk_null())); }));                              // a rule without its constraints
    CHECK(refused([&](Canon::Record& r) { in_first(r, 7, set(4, Canon::mk_uint(static_cast<std::uint64_t>(Outcome::Compatible)))); }));  // another outcome
    CHECK(refused([&](Canon::Record& r) { drop(7)(r); }));                                                             // no decisions at all
    CHECK(refused([&](Canon::Record& r) { set(1, Canon::mk_uint(1))(r); }));                                           // behind its own content
    CHECK(refused([&](Canon::Record& r) { for (auto& f : r) if (f.first == 4) { Canon::Seq s = f.second.as_seq(); s.push_back(s[0]); f.second = Canon::mk_seq(std::move(s)); } }));  // a rule twice
}

CASE(snapshots_of_the_previous_version_load) {
    CompatibilityRegistry reg;
    const ProfileId a = reg.register_profile(ProfileKind::Device, device("12.0"));
    reg.register_rule(rule());
    const CompatibilityDecision d = reg.evaluate_pair(a.value, a.value);
    const std::vector<std::uint8_t> old = rewrap(reg.snapshot(), [](Canon::Record& r) {
        std::erase_if(r, [](const auto& f) { return f.first >= 8; });
        in_first(r, 7, [](Canon::Record& x) {
            std::erase_if(x, [](const auto& f) { return f.first == 17; });
            for (auto& f : x) if (f.first == 1) f.second = Canon::mk_uuid(Uuid());   // EXACT had no identity
        });
    });
    std::unique_ptr<CompatibilityRegistry> back;
    CHECK(!throws([&] { back = CompatibilityRegistry::recover(old); }));
    const auto r = back ? back->replay_decision(CompatibilityDecisionId(d.decision_id)) : std::nullopt;
    CHECK(r && r->outcome == Outcome::Exact && r->digest == d.digest && !r->explanation.empty());
}

CASE(a_save_replaces_the_file_as_a_whole) {
    const auto dir = std::filesystem::temp_directory_path() / ("compat_save_" + Uuid::genseed().to_string());
    std::filesystem::create_directories(dir);
    const std::string file = (dir / "registry.snap").string();
    CompatibilityRegistry reg;
    for (std::uint64_t i = 0; i < 4000; ++i) reg.register_profile(ProfileKind::Device, device("12.0", i));
    CHECK(reg.save(file));
    const auto size = std::filesystem::file_size(file);
    std::atomic<bool> done{false};
    bool saved = true;
    std::thread writer([&] { for (int i = 0; i < 40; ++i) saved = reg.save(file) && saved; done = true; });
    std::size_t partial = 0;
    while (!done) {
        std::error_code ec;
        const auto now = std::filesystem::file_size(file, ec);
        if (!ec && now != size) ++partial;
    }
    writer.join();
    CHECK(saved);
    CHECK(partial == 0);
    CHECK(std::distance(std::filesystem::directory_iterator(dir), std::filesystem::directory_iterator()) == 1);   // nothing left behind
    CHECK(!reg.save((dir / "missing" / "x").string()));
    std::filesystem::remove_all(dir);
}

// ---- encoding ---------------------------------------------------------------------

CASE(an_element_cannot_leave_its_segment) {
    auto be = [](std::vector<std::uint8_t>& o, std::uint32_t v) { for (int s = 24; s >= 0; s -= 8) o.push_back(static_cast<std::uint8_t>(v >> s)); };
    // A record of one byte whose only field starts in it and claims 512 MiB behind it.
    std::vector<std::uint8_t> bytes = {0x43, 0x52, 0x43, 0x46, 0x01, static_cast<std::uint8_t>(CanonKind::Record)};
    be(bytes, 1);
    be(bytes, 7);
    bytes.push_back(static_cast<std::uint8_t>(CanonKind::Str));
    be(bytes, 512u << 20);
    CHECK(throws([&] { canonical_decode(bytes); }));
}

CASE(whatever_is_encoded_can_be_decoded) {
    CHECK(canonical_fingerprint(canonical_decode(canonical_encode(nested(128)))) == canonical_fingerprint(nested(128)));
    CHECK(throws([&] { canonical_encode(nested(129)); }));
}

CASE(an_identity_is_written_in_one_of_two_forms) {
    CHECK(Uuid::from_string("00112233-4455-6677-8899-aabbccddeeff") == Uuid::from_string("00112233445566778899aabbccddeeff"));
    CHECK(throws([] { Uuid::from_string("0011-22334455-6677-8899-aabbccddeeff"); }));
    CHECK(throws([] { Uuid::from_string("00112233445566778899aabbccddeeff----"); }));
}

// ---- coordinator ------------------------------------------------------------------

std::uint16_t next_port() {
    static unsigned n = 0;
    return static_cast<std::uint16_t>(20000 + (GetCurrentProcessId() * 37 + n++) % 20000);
}

struct Server {
    std::uint16_t port = next_port();
    CoordinatorServer server;
    std::thread thread;
    explicit Server(std::unique_ptr<CompatibilityRegistry> seed = nullptr) : server(port, std::move(seed)), thread([this] { server.run(); }) {}
    ~Server() {
        RegistryClient c(port);
        std::string err;
        while (!c.connect(err)) Sleep(5);
        c.shutdown(err);
        thread.join();
    }
};

struct Client : RegistryClient {
    std::string err;
    explicit Client(std::uint16_t port) : RegistryClient(port) { while (!connect(err)) Sleep(5); }
};

CASE(a_rule_arrives_complete) {
    Server s;
    Client c(s.port);
    Uuid boot, k, d;
    CHECK(c.register_source("src", "*", boot, c.err));
    CHECK(c.register_profile("src", boot, 1, kernel("12.0"), ProfileKind::Kernel, "kernel", k, c.err));
    CHECK(c.register_profile("src", boot, 1, device("12.0"), ProfileKind::Device, "device", d, c.err));
    auto outcome = [&](CompatibilityRule r) {
        static int priority = 0;
        r.priority = ++priority;   // the newest rule decides
        CompatibilityDecision out;
        CHECK(c.register_rule("src", boot, 1, r, c.err));
        CHECK(c.query_pair(k, d, out, c.err));
        return out;
    };
    CompatibilityRule forbid = rule();
    forbid.kind = RuleKind::ExplicitIncompat;
    CHECK(outcome(forbid).outcome == Outcome::Incompatible);
    CompatibilityRule in_set = rule({constraint(PredOp::InSet, "dtype")});
    in_set.required[0].set.push_back(str("f16"));
    CHECK(outcome(in_set).outcome == Outcome::Compatible);
    CompatibilityRule cond = rule();
    cond.kind = RuleKind::Conditional;
    cond.conditions.push_back(constraint(PredOp::Eq, "dtype", "", str("f32")));
    CHECK(outcome(cond).outcome == Outcome::Conditional);
    CompatibilityRule adapt = rule();
    adapt.kind = RuleKind::Adaptation;
    adapt.adaptations = {"cast"};
    const CompatibilityDecision a = outcome(adapt);
    CHECK(a.outcome == Outcome::CompatibleWithAdaptation && a.adaptations == adapt.adaptations);
    CHECK(a.digest != Sha256::Digest{} && a.rule_generation.value != 0 && a.registry_generation.value != 0);
    CompatibilityRule any = rule();
    any.any_of.push_back(constraint(PredOp::Eq, "abi", "", str("cuda")));
    const CompatibilityDecision m = outcome(any);
    CHECK(m.outcome == Outcome::InsufficientEvidence && m.missing_evidence == std::vector<std::string>{"abi"});
    CompatibilityDecision r;
    CHECK(c.query_requirement(k, d, r, c.err) && !r.explanation.empty());
}

CASE(evidence_arrives_complete) {
    Server s;
    Client c(s.port);
    Uuid boot;
    CHECK(c.register_source("src", "*", boot, c.err));
    EvidenceRecord e;
    e.id = EvidenceId::genseed();
    e.subject = Uuid::genseed();
    e.field = "total_memory";
    e.value = Canon::mk_uint(32);
    e.provenance = "nvml";
    e.kind = EvidenceKind::Measured;
    e.validated = true;
    CHECK(c.register_evidence("src", boot, 1, e, c.err));
    NetMessage snap;
    CHECK(c.send(MsgType::Snapshot, Canon::mk_record({}), snap, c.err));
    const std::string& raw = snap.payload.field(1)->as_string();
    const auto reg = CompatibilityRegistry::recover(std::vector<std::uint8_t>(raw.begin(), raw.end()));
    const EvidenceRecord* got = reg->find_evidence(e.id);
    CHECK(got && got->subject == e.subject && got->provenance == "nvml" && got->kind == EvidenceKind::Measured && got->validated);
}

CASE(a_source_acts_within_its_scope) {
    Server s;
    Client c(s.port);
    Uuid all, dev, k, d, x;
    CHECK(c.register_source("all", "*", all, c.err));
    CHECK(c.register_source("dev", "device", dev, c.err));
    CHECK(c.register_profile("all", all, 1, kernel("12.0"), ProfileKind::Kernel, "kernel", k, c.err));
    CHECK(c.register_profile("dev", dev, 1, device("12.0"), ProfileKind::Device, "device", d, c.err));
    CHECK(!c.register_profile("dev", dev, 1, kernel("9.0"), ProfileKind::Kernel, "device", x, c.err));   // a kernel labelled as a device
    CHECK(c.err == "source not authorized for domain");
    CHECK(!c.invalidate("dev", dev, 1, k, "not mine", c.err));
    CompatibilityDecision q;
    CHECK(c.query_pair(k, k, q, c.err) && q.outcome == Outcome::Exact);   // still valid
    CompatibilityRule theirs = rule();
    theirs.domain = "kernel";
    CHECK(c.register_rule("all", all, 1, theirs, c.err));
    CompatibilityRule mine = theirs;
    mine.domain = "device";
    mine.left_kind = mine.right_kind = ProfileKind::Device;
    CHECK(!c.register_rule("dev", dev, 1, mine, c.err));   // replaces a rule of another domain
    EvidenceRecord e;
    e.subject = k;
    CHECK(!c.register_evidence("dev", dev, 1, e, c.err));
    e.subject = d;
    CHECK(c.register_evidence("dev", dev, 1, e, c.err));
    CHECK(c.invalidate("dev", dev, 1, d, "mine", c.err));
    CHECK(!c.invalidate("all", all, 1, Uuid::genseed(), "nothing there", c.err));   // not reported as done
}

CASE(a_restarted_source_does_not_go_back) {
    auto seed = std::make_unique<CompatibilityRegistry>();
    EvidenceRecord e;
    e.source = "old";
    e.source_generation = Generation{7};
    e.field = "f";
    seed->register_evidence(e);
    Server s(std::move(seed));
    Client c(s.port);
    Uuid boot, again, old, id;
    CHECK(c.register_source("src", "*", boot, c.err));
    CHECK(c.register_profile("src", boot, 5, device("12.0"), ProfileKind::Device, "device", id, c.err));
    CHECK(c.register_source("src", "*", again, c.err));
    CHECK(!c.register_profile("src", again, 4, device("9.0"), ProfileKind::Device, "device", id, c.err));
    CHECK(c.register_profile("src", again, 5, device("9.0"), ProfileKind::Device, "device", id, c.err));
    CHECK(c.register_source("old", "*", old, c.err));   // known from the recovered registry only
    CHECK(!c.register_profile("old", old, 6, device("8.0"), ProfileKind::Device, "device", id, c.err));
    CHECK(c.register_profile("old", old, 7, device("8.0"), ProfileKind::Device, "device", id, c.err));
}

CASE(a_malformed_rule_is_refused) {
    Server s;
    Client c(s.port);
    Uuid boot;
    CHECK(c.register_source("src", "*", boot, c.err));
    auto send = [&](Canon required, Canon priority) {
        NetMessage resp;
        return c.send(MsgType::RegisterRule, record({{1, str("src")}, {2, Canon::mk_uuid(boot)}, {3, Canon::mk_uint(1)}, {4, Canon::mk_uuid(Uuid::genseed())},
            {6, str("pair")}, {7, str("d")}, {8, std::move(priority)}, {9, Canon::mk_uint(1)}, {10, std::move(required)}, {11, Canon::mk_seq({})}, {100, Canon::mk_uint(c.epoch())}}), resp, c.err);
    };
    CHECK(send(Canon::mk_seq({}), Canon::mk_int(1)));
    CHECK(!send(Canon::mk_uint(1), Canon::mk_int(1)));                       // would apply to everything
    CHECK(!send(Canon::mk_seq({Canon::mk_null()}), Canon::mk_int(1)));
    CHECK(!send(Canon::mk_seq({}), Canon::mk_int(std::int64_t{1} << 32)));   // would become priority 0
}

// Answers the first request on a connection with `bytes`, further ones not at all.
struct FakeCoordinator {
    SOCKET ls = INVALID_SOCKET;
    std::uint16_t port = 0;
    std::thread thread;
    explicit FakeCoordinator(std::vector<std::uint8_t> bytes) {
        ls = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int len = sizeof(a);
        ::bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(ls, 1);
        ::getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        thread = std::thread([this, bytes = std::move(bytes)] {
            SOCKET s = ::accept(ls, nullptr, nullptr);
            char buf[4096];
            if (::recv(s, buf, sizeof(buf), 0) > 0) ::send(s, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
            while (::recv(s, buf, sizeof(buf), 0) > 0) {
            }
            ::closesocket(s);
        });
    }
    ~FakeCoordinator() {
        thread.join();
        ::closesocket(ls);
    }
};

CASE(an_answer_without_an_outcome_is_not_exact) {
    for (const Canon& payload : {record({}), record({{1, Canon::mk_uint(99)}})}) {
        FakeCoordinator f(frame_message(MsgType::Decision, payload));
        Client c(f.port);
        CompatibilityDecision d;
        CHECK(!c.query_pair(Uuid::genseed(), Uuid::genseed(), d, c.err));
        CHECK(d.outcome == Outcome::Unknown);
        c.close();
    }
}

CASE(a_broken_exchange_ends_the_connection) {
    // A header that announces too much, followed by what looks like an answer.
    std::vector<std::uint8_t> bytes = {0x43, 0x52, 0x4E, 0x57, 1, 7, 0xFF, 0xFF, 0xFF, 0xFF};
    const std::vector<std::uint8_t> answer = frame_message(MsgType::Decision, record({{1, Canon::mk_uint(1)}}));
    bytes.insert(bytes.end(), answer.begin(), answer.end());
    FakeCoordinator f(bytes);
    Client c(f.port);
    CompatibilityDecision d;
    CHECK(!c.query_pair(Uuid::genseed(), Uuid::genseed(), d, c.err));
    CHECK(!c.query_pair(Uuid::genseed(), Uuid::genseed(), d, c.err));   // not the leftover of the first
    c.close();
}

CASE(a_message_beyond_the_frame_limit_is_not_sent) {
    CHECK(throws([] { frame_message(MsgType::Ack, record({{1, Canon::mk_bytes(std::string((64u << 20) + 1, 'x'))}})); }));
}

CASE(stop_ends_a_coordinator_with_an_idle_peer) {
    const std::uint16_t port = next_port();
    CoordinatorServer server(port);
    std::thread t([&] { server.run(); });
    Client idle(port);
    Uuid boot;
    CHECK(idle.register_source("src", "*", boot, idle.err));   // being served from here on
    server.stop();
    t.join();
    CHECK(!idle.register_source("src", "*", boot, idle.err));
}

CASE(a_port_belongs_to_one_coordinator) {
    CoordinatorServer first(0), second(0);
    std::string err;
    CHECK(first.start(err) && first.port() != 0);
    CoordinatorServer same(first.port());
    CHECK(!same.start(err) && !err.empty());
    CHECK(second.start(err) && second.port() != first.port());
    second.stop();
    second.run();   // returns: it was stopped before it began
}

} // namespace

int main(int argc, char** argv) {
    WSADATA wd;
    WSAStartup(MAKEWORD(2, 2), &wd);
    const std::string only = argc == 3 && std::string(argv[1]) == "--only" ? argv[2] : "";
    std::size_t ran = 0;
    for (const Case& c : cases()) {
        if (!only.empty() && only != c.name) continue;
        ++ran;
        TEST(c.name);
        try { c.run(); } catch (const std::exception& e) { std::printf("[FAIL] %s threw %s\n", c.name, e.what()); testutil::failures()++; }
        std::fflush(stdout);
    }
    CHECK(ran > 0);
    WSACleanup();
    RUN_TESTS();
}
