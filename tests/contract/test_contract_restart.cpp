// Recovery Coordinator - what the README promises about a coordinator that ends
// and a successor that takes over.
#include <map>

#include "contract_common.hpp"

using namespace contract;

namespace {

[[nodiscard]] json::Value parsed(const std::string& text) {
    json::Decoder decoder(text);
    auto value = decoder.decode();
    RC_REQUIRE_MSG(value.has_value(), "the snapshot is not JSON");
    return value.value();
}

/// One part of the snapshot, as text.
[[nodiscard]] std::string part(const Engine& engine, const char* name) {
    return json::encode(parsed(engine.snapshot_json()).object().at(name));
}

}  // namespace

// "An attempt is durably recorded before any consequential external dispatch",
// and a successor finishes the plan from every record at which the process may
// have died, with each effect carried out once.
RC_TEST(a_successor_finishes_from_every_point_of_death) {
    Room first;
    first.options.restart_policy = RestartPolicy::ReconcileThenRedispatch;
    first.open();
    const ExecutionId execution = first.start({step(1, "one"), step(2, "two", "", {after(1)})});
    const std::size_t begin = first.tape.records.size();

    // What the authority has carried out after the request that was sent when the
    // tape held this many records.
    std::map<std::size_t, std::map<std::string, int>> carried_out_at;
    first.desk.on_dispatch["one"] = first.desk.on_dispatch["two"] = [&](const Request& request) {
        ++first.desk.carried_out[request.idempotency_key()];
        carried_out_at[first.tape.records.size()] = first.desk.carried_out;
        return done(request);
    };
    first.tick(4);
    RC_REQUIRE_EQ(first.lifecycle(execution), std::string{"complete"});

    std::string stuck;
    for (std::size_t length = begin; length <= first.tape.records.size(); ++length) {
        for (const bool arrived : {false, true}) {
            // A request that was under way when the process died may or may not
            // have been carried out; both are tried.
            std::map<std::string, int> known;
            for (const auto& [at, keys] : carried_out_at) {
                if (at < length || (at == length && arrived)) {
                    known = keys;
                }
            }
            Room next;
            next.options.restart_policy = RestartPolicy::ReconcileThenRedispatch;
            next.tape.records.assign(first.tape.records.begin(),
                                     first.tape.records.begin() + static_cast<std::ptrdiff_t>(length));
            next.epoch = 1;
            next.desk.carried_out = known;
            next.open();
            next.tick(6);
            std::size_t effects = 0;
            for (const auto& [key, times] : next.desk.carried_out) {
                (void)key;
                effects += static_cast<std::size_t>(times);
            }
            if (next.lifecycle(execution) != "complete" || effects != 2) {
                stuck += " record " + std::to_string(length - begin) + (arrived ? " (carried out)" : "") + ": " +
                         next.lifecycle(execution) + " with " + std::to_string(effects) + " effects;";
            }
        }
    }
    RC_REQUIRE_MSG(stuck.empty(), "the successor did not finish from" + stuck);
}

// A step that was verified on its second attempt is verified after a restart.
RC_TEST(a_step_verified_on_a_retry_stays_verified) {
    Room room;
    room.open();
    int calls = 0;
    room.desk.on_dispatch["shaky"] = [&](const Request& request) -> Result<AdapterResponse> {
        return ++calls == 1 ? AdapterResponse::failed("not yet") : done(request);
    };
    const ExecutionId execution = room.start({step(1, "shaky"), step(2, "next", "", {after(1)})});
    room.tick(2);
    RC_REQUIRE_EQ(room.state(execution, 1), std::string{"verified"});
    const std::string executions = part(*room.engine, "executions");
    room.open();
    RC_REQUIRE_EQ(room.state(execution, 1), std::string{"verified"});
    RC_REQUIRE_EQ(part(*room.engine, "executions"), executions);
    room.tick(2);
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
}

// A published plan stays published.
RC_TEST(a_published_plan_can_be_started_after_a_restart) {
    Room room;
    room.open();
    const PlanId plan = room.publish(room.definition({step(1, "do")}));
    room.open();
    RC_REQUIRE_OK(room.engine->publish_plan(plan));
    const ExecutionId execution = RC_REQUIRE_OK(room.engine->start_execution(plan));
    room.tick();
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
    room.open();
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
}

// A new incarnation gives nothing the identity of something that exists.
RC_TEST(a_successor_gives_new_plans_new_identities) {
    Room room;
    room.open();
    const PlanId first = room.publish(room.definition({step(1, "first")}, "first"));
    const ExecutionId earlier = RC_REQUIRE_OK(room.engine->start_execution(first));
    room.tick();
    room.open();
    const PlanId second = room.publish(room.definition({step(1, "second")}, "second"));
    RC_REQUIRE(first != second);
    RC_REQUIRE_EQ(room.engine->plan(first)->name(), std::string{"first"});
    const ExecutionId later = RC_REQUIRE_OK(room.engine->start_execution(second));
    RC_REQUIRE(earlier != later);
    room.tick();
    RC_REQUIRE_EQ(room.lifecycle(later), std::string{"complete"});
    room.open();
    RC_REQUIRE_EQ(room.engine->plan_ids().size(), std::size_t{2});
    RC_REQUIRE_EQ(room.engine->execution_ids().size(), std::size_t{2});
    RC_REQUIRE_EQ(room.view(earlier).attempts.size(), std::size_t{1});
}

// Withdrawing a draft must not make the log unreadable.
RC_TEST(a_superseded_draft_does_not_close_the_log_for_ever) {
    Room room;
    room.open();
    const PlanId draft = RC_REQUIRE_OK(room.engine->propose_plan(room.definition({step(1, "do")})));
    RC_REQUIRE_OK(room.engine->supersede_plan(draft, "second thoughts"));
    RC_REQUIRE(!room.engine->publish_plan(draft).has_value());
    room.open();
    RC_REQUIRE_EQ(room.engine->plan_ids().size(), std::size_t{0});
}

// "Refused once a point of no return has been verified", by a successor too.
RC_TEST(a_successor_knows_that_a_point_of_no_return_was_passed) {
    Room room;
    room.open();
    StepSpec commit = step(1, "commit", "revert");
    commit.requests.front().point_of_no_return = true;
    const ExecutionId execution = room.start({commit, step(2, "next", "", {after(1)})});
    room.tick();
    room.open();
    RC_REQUIRE(room.view(execution).point_of_no_return_passed);
    const Error refused =
        RC_REQUIRE_ERR(room.engine->begin_compensation(execution, "back"), ErrorClass::PreconditionFailed);
    RC_REQUIRE_EQ(refused.code(), std::string{"execution.irreversible"});
    RC_REQUIRE_OK(room.engine->abandon_execution(execution, "handed over"));
}

// "The number of compensation rounds per execution is bounded."
RC_TEST(a_successor_counts_the_compensation_rounds_already_used) {
    Room room;
    room.open();
    const ExecutionId execution = room.start({step(1, "do", "undo"), step(2, "next", "", {after(1)})});
    room.tick();
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    RC_REQUIRE_EQ(room.view(execution).compensation_rounds, std::uint32_t{1});
    room.open();
    RC_REQUIRE_EQ(room.view(execution).compensation_rounds, std::uint32_t{1});
    room.tick(2);
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensated"});
}

// An open that is refused leaves nothing behind, and the same coordinator can be
// opened again after a shutdown.
RC_TEST(a_refused_open_can_be_repeated_with_a_newer_epoch) {
    Room room;
    room.open();
    const ExecutionId execution = room.start({step(1, "do")});
    Engine engine{room.tape, room.desk, room.clock, room.options};
    const Error refused = RC_REQUIRE_ERR(engine.open(Epoch{1}, "late"), ErrorClass::StaleAuthority);
    RC_REQUIRE_EQ(refused.code(), std::string{"epoch.not_advancing"});
    RC_REQUIRE_EQ(engine.execution_ids().size(), std::size_t{0});
    RC_REQUIRE_OK(engine.open(Epoch{2}, "second"));
    engine.shutdown();
    RC_REQUIRE_OK(engine.open(Epoch{3}, "third"));
    RC_REQUIRE_OK(engine.tick());
    RC_REQUIRE_EQ(std::string{to_string(engine.execution(execution)->lifecycle)}, std::string{"complete"});
}

// "Evidence accepted under a previous incarnation is fenced at restart. Present
// it again if it is still true."
RC_TEST(evidence_presented_again_after_a_restart_is_current_again) {
    Room room;
    room.open();
    StepSpec gated = step(1, "gated");
    ReadinessGate gate;
    gate.domain = Domain::Power;
    gate.required_keys = {"feed"};
    gated.gates.push_back(gate);
    const ExecutionId execution = room.start({gated});
    const AdapterObservation feed{Domain::Power, 1, "meter", "feed", Reading::flag(true), TimePoint{900}, power(),
                                  false};
    RC_REQUIRE_OK(room.engine->observe(feed));
    room.open();
    room.tick();
    RC_REQUIRE_EQ(room.desk.dispatched.size(), std::size_t{0});
    RC_REQUIRE_OK(room.engine->observe(feed));
    room.tick();
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
}

// The report counts attempts whose outcome is unknown, not records about them.
RC_TEST(the_recovery_report_counts_attempts_that_are_unresolved_now) {
    Room room;
    room.open();
    room.desk.on_dispatch["lost"] = [&](const Request& request) -> Result<AdapterResponse> {
        ++room.desk.carried_out[request.idempotency_key()];
        return AdapterResponse::indeterminate("no answer");
    };
    const ExecutionId execution = room.start({step(1, "lost")});
    room.tick();
    RC_REQUIRE_EQ(room.open().ambiguous_attempts, std::uint64_t{1});
    room.tick();
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
    RC_REQUIRE_EQ(room.open().ambiguous_attempts, std::uint64_t{0});
}

// Whatever text a plan, an authority or its evidence carries, a successor reads
// what was written.
RC_TEST(every_text_survives_a_restart) {
    Room room;
    const std::string odd = "a \"quoted\" \\ back\\\\slash\n\ttab \x01\x7f \xe6\x97\xa5 {\"x\":[1,2]}";
    const AuthorityRef authority{"power " + odd, "instance " + odd, 1, Digest::of("odd")};
    Engine engine{room.tape, room.desk, room.clock, room.options};
    RC_REQUIRE_OK(engine.open(Epoch{1}, "incarnation " + odd));
    RC_REQUIRE_OK(engine.accept_authority(Domain::Power, authority));
    RC_REQUIRE_OK(engine.observe(AdapterObservation{Domain::Power, 1, "meter " + odd, "key " + odd,
                                                    Reading::text(odd), TimePoint{900}, authority, false}));
    room.desk.on_dispatch["do " + odd] = [&](const Request& request) {
        AdapterResponse response = AdapterResponse::completed("detail " + odd);
        response.add_observation(AdapterObservation{Domain::Power, 1, "meter " + odd, "effect " + odd,
                                                    Reading::text(odd), TimePoint{950}, authority, false});
        EffectAssessment assessment;
        assessment.status = EffectStatus::Verified;
        assessment.expectation = assessment.observed = request.binding_digest();
        assessment.authority = authority;
        assessment.detail = odd;
        response.add_assessment(std::move(assessment));
        return response;
    };
    StepSpec spec = step(1, "do " + odd, "undo " + odd);
    spec.name = "step " + odd;
    spec.requests.front().parameters = "{\"note\":\"x\"}";
    spec.evidence_domains = {Domain::Power, Domain::Cooling};
    spec.deadline = TimePoint{123456789123456789ull};
    ReadinessGate gate;
    gate.domain = Domain::Power;
    gate.required_keys = {"key " + odd, "key " + odd};
    gate.expected.emplace("key " + odd, Reading::text(odd));
    gate.max_age = Duration{1000};
    spec.gates.push_back(gate);
    PlanDefinition plan;
    plan.name = "plan " + odd;
    plan.scope = "scope " + odd;
    plan.steps = {spec};
    plan.authority_requirements.emplace(Domain::Power, authority);
    plan.freshness_requirements.emplace(Domain::Power, Duration{1000});
    const PlanId id = RC_REQUIRE_OK(engine.propose_plan(plan));
    RC_REQUIRE_OK(engine.publish_plan(id));
    const ExecutionId execution = RC_REQUIRE_OK(engine.start_execution(id));
    RC_REQUIRE_OK(engine.tick());
    RC_REQUIRE_EQ(std::string{to_string(engine.execution(execution)->lifecycle)}, std::string{"complete"});
    RC_REQUIRE_OK(engine.supersede_plan(id, "reason " + odd));

    Engine successor{room.tape, room.desk, room.clock, room.options};
    RC_REQUIRE_OK(successor.open(Epoch{2}, "second"));
    for (const char* name : {"authority", "plans", "executions", "evidence", "attempts"}) {
        RC_REQUIRE_EQ(part(successor, name), part(engine, name));
    }
}
