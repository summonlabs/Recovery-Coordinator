// Recovery Coordinator - what the README promises about a running coordinator.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>

#include "contract_common.hpp"

using namespace contract;

// "Adapters are called under the lock and may not re-enter the engine", and the
// call is refused with engine.reentrant instead of deadlocking.
RC_TEST(an_adapter_that_calls_back_is_refused_and_not_blocked) {
    Room room;
    room.open();
    std::string answer;
    room.desk.on_dispatch["callback"] = [&](const Request& request) -> Result<AdapterResponse> {
        try {
            const auto inner = room.engine->tick();
            answer = inner.has_value() ? "accepted" : inner.error().code();
        } catch (const std::exception& failure) {
            answer = std::string{"exception: "} + failure.what();
        }
        return done(request);
    };
    const ExecutionId execution = room.start({step(1, "callback")});
    room.tick();
    RC_REQUIRE_EQ(answer, std::string{"engine.reentrant"});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
}

// A request that ended in an exception may have been carried out.
RC_TEST(an_adapter_that_throws_leaves_an_attempt_that_is_asked_about) {
    Room room;
    room.open();
    room.desk.on_dispatch["throws"] = [&](const Request& request) -> Result<AdapterResponse> {
        ++room.desk.carried_out[request.idempotency_key()];
        throw std::runtime_error("the connection broke");
    };
    const ExecutionId execution = room.start({step(1, "throws")});
    try {
        (void)room.engine->tick();
    } catch (const std::exception&) {
    }
    room.tick(2);
    RC_REQUIRE_EQ(room.desk.inspected.size(), std::size_t{1});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"complete"});
}

// An observation the evidence store refuses is no evidence, but the request it
// came with has been sent.
RC_TEST(a_refused_observation_does_not_lose_the_answer_it_came_with) {
    Room room;
    room.options.max_attempts_per_step = 1;
    room.open();
    room.desk.on_dispatch["noisy"] = [](const Request&) -> Result<AdapterResponse> {
        AdapterResponse response = AdapterResponse::refused("not now");
        response.add_observation(AdapterObservation{Domain::Power, 1, "desk", "effect", Reading::flag(false),
                                                    TimePoint{}, AuthorityRef{}, false});
        return response;
    };
    const ExecutionId execution = room.start({step(1, "noisy")});
    (void)room.engine->tick();
    RC_REQUIRE_EQ(room.state(execution, 1), std::string{"refused"});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"blocked"});
}

// "Compensated: every verified step was reversed."
RC_TEST(compensation_does_not_end_while_an_undo_is_in_flight) {
    Room room;
    room.open();
    room.desk.on_dispatch["fail"] = [](const Request&) { return AdapterResponse::failed("broken"); };
    room.desk.on_dispatch["undo"] = [](const Request&) { return AdapterResponse::in_progress("started"); };
    room.desk.on_inspect["undo"] = [](const Request&) { return AdapterResponse::in_progress("still running"); };
    const ExecutionId execution = room.start({step(1, "do", "undo"), step(2, "fail", "", {after(1)})});
    room.tick(5);
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"blocked"});
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    room.tick(2);
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensating"});
    room.desk.on_inspect["undo"] = [](const Request& request) { return done(request); };
    room.tick(2);
    RC_REQUIRE_EQ(room.state(execution, 1), std::string{"compensated"});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensated"});
}

// The attempt budget of a step holds for its compensation as well.
RC_TEST(a_failed_undo_is_tried_again_while_the_budget_lasts) {
    Room room;
    room.open();
    int undone = 0;
    room.desk.on_dispatch["undo"] = [&](const Request& request) -> Result<AdapterResponse> {
        return ++undone < 3 ? AdapterResponse::failed("jammed") : done(request);
    };
    room.desk.on_dispatch["wait"] = [](const Request&) { return AdapterResponse::refused("no"); };
    const ExecutionId execution = room.start({step(1, "do", "undo"), step(2, "wait", "", {after(1)})});
    room.tick(5);
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    room.tick(4);
    RC_REQUIRE_EQ(undone, 3);
    RC_REQUIRE_EQ(room.state(execution, 1), std::string{"compensated"});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensated"});
}

// "The plan's reversible effects were undone": a step without a way back ends as
// uncompensable, and does not hold the walk for ever.
RC_TEST(a_step_without_a_way_back_does_not_hold_compensation) {
    Room room;
    room.open();
    room.desk.on_dispatch["fail"] = [](const Request&) { return AdapterResponse::refused("no"); };
    const ExecutionId execution =
        room.start({step(1, "do", "undo"), step(2, "final", "", {after(1)}), step(3, "fail", "", {after(2)})});
    room.tick(8);
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    room.tick(4);
    RC_REQUIRE_EQ(room.state(execution, 1), std::string{"compensated"});
    RC_REQUIRE_EQ(room.state(execution, 2), std::string{"uncompensable"});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensated"});
}

// Once compensation has begun, no forward effect may be requested again, and an
// unanswered one keeps the walk open.
RC_TEST(no_forward_request_is_sent_again_during_compensation) {
    Room room;
    room.options.restart_policy = RestartPolicy::ReconcileThenRedispatch;
    room.open();
    room.desk.on_dispatch["lost"] = [](const Request&) { return AdapterResponse::indeterminate("no answer"); };
    room.desk.on_inspect["lost"] = [](const Request&) { return AdapterResponse::indeterminate("no answer"); };
    const ExecutionId execution = room.start({step(1, "do", "undo"), step(2, "lost", "", {after(1)})});
    room.tick(3);
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    room.tick(3);
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensating"});
    room.desk.on_inspect["lost"] = [](const Request&) { return AdapterResponse::unknown("never arrived"); };
    room.tick(3);
    RC_REQUIRE_EQ(room.desk.times_dispatched("lost"), std::size_t{1});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"compensated"});
}

// Compensation is "refused once a point of no return has been verified", also
// when the answer arrives after it was begun.
RC_TEST(a_point_of_no_return_that_is_learned_late_stops_compensation) {
    Room room;
    room.open();
    StepSpec commit = step(2, "commit", "revert", {after(1)});
    commit.requests.front().point_of_no_return = true;
    room.desk.on_dispatch["commit"] = [&](const Request& request) {
        ++room.desk.carried_out[request.idempotency_key()];
        return AdapterResponse::indeterminate("no answer");
    };
    const ExecutionId execution = room.start({step(1, "do", "undo"), commit});
    room.tick(2);
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    room.tick(3);
    RC_REQUIRE(room.view(execution).point_of_no_return_passed);
    RC_REQUIRE_EQ(room.desk.times_dispatched("undo"), std::size_t{0});
    RC_REQUIRE_EQ(room.desk.times_dispatched("revert"), std::size_t{0});
    RC_REQUIRE_OK(room.engine->abandon_execution(execution, "the crew takes over"));
}

// The view names every attempt, in both directions.
RC_TEST(a_compensation_attempt_does_not_hide_the_attempt_it_undoes) {
    Room room;
    room.open();
    room.desk.on_dispatch["fail"] = [](const Request&) { return AdapterResponse::refused("no"); };
    const ExecutionId execution = room.start({step(1, "do", "undo"), step(2, "fail", "", {after(1)})});
    room.tick(5);
    const std::size_t before = room.view(execution).attempts.size();
    RC_REQUIRE_OK(room.engine->begin_compensation(execution, "back"));
    room.tick();
    RC_REQUIRE_EQ(room.view(execution).attempts.size(), before + 1);
}

// "Calling it twice with no new evidence changes nothing the second time;
// TickReport::idle says so."
RC_TEST(a_tick_that_learns_nothing_records_nothing) {
    Room room;
    room.open();
    room.desk.on_dispatch["slow"] = [](const Request&) { return AdapterResponse::in_progress("under way"); };
    room.desk.on_inspect["slow"] = [](const Request&) { return AdapterResponse::in_progress("under way"); };
    (void)room.start({step(1, "slow")});
    room.tick(2);
    const std::size_t records = room.tape.records.size();
    for (int i = 0; i < 5; ++i) {
        const TickReport report = RC_REQUIRE_OK(room.engine->tick());
        RC_REQUIRE_EQ(room.tape.records.size(), records);
        RC_REQUIRE(report.idle);
    }
}

// "An attempt the coordinator could not resolve within the observation budget"
// is reported, whether the authority is silent or cannot be reached.
RC_TEST(the_observation_budget_ends_the_wait_for_an_unreachable_authority) {
    Room room;
    room.options.observation_budget = Duration{100};
    room.open();
    const auto unreachable = [](const Request&) -> Result<AdapterResponse> {
        return errors::operation_failed("desk.transport", "no route");
    };
    room.desk.on_dispatch["far"] = unreachable;
    room.desk.on_inspect["far"] = unreachable;
    const ExecutionId execution = room.start({step(1, "far")});
    room.tick(2);
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"running"});
    room.clock.advance(Duration{101});
    room.tick(2);
    RC_REQUIRE_EQ(std::string{to_string(room.view(execution).attempts.front().status)}, std::string{"unverifiable"});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"blocked"});
    RC_REQUIRE_EQ(room.desk.times_dispatched("far"), std::size_t{1});
}

// "A step whose deadline passed can never be verified."
RC_TEST(a_step_is_not_requested_after_its_deadline) {
    Room room;
    room.open();
    StepSpec late = step(1, "late");
    late.deadline = TimePoint{2000};
    const ExecutionId execution = room.start({late});
    room.clock.advance(Duration{5000});
    room.tick();
    RC_REQUIRE_EQ(room.desk.dispatched.size(), std::size_t{0});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"stale"});
}

// The fence of an execution names the domains it was raised for.
RC_TEST(a_fence_raised_by_a_tick_names_the_domain) {
    Room room;
    room.open();
    const ExecutionId execution = room.start({step(1, "do")});
    RC_REQUIRE_OK(room.engine->retire_authority(Domain::Power, "handover"));
    room.tick();
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"stale"});
    RC_REQUIRE_EQ(room.view(execution).fenced_domains.size(), std::size_t{1});
}

// "Complete requires every step verified": a request that is never sent cannot
// be part of a completed plan.
RC_TEST(a_step_with_two_requests_is_never_reported_complete_after_one) {
    Room room;
    room.open();
    StepSpec both = step(1, "first");
    RequestBinding second = both.requests.front();
    second.binding = 2;
    second.operation = "second";
    both.requests.push_back(second);
    const auto plan = room.engine->propose_plan(room.definition({both}));
    if (plan.has_value()) {
        RC_REQUIRE_OK(room.engine->publish_plan(plan.value()));
        const ExecutionId execution = RC_REQUIRE_OK(room.engine->start_execution(plan.value()));
        room.tick(4);
        RC_REQUIRE_MSG(room.lifecycle(execution) != "complete" || room.desk.times_dispatched("second") == 1,
                       "the plan is complete and its second request was never sent");
    }
}

// A plan names how old the evidence may be that it acts on, and the coordinator
// has a bound for a plan that names none.
RC_TEST(a_plan_is_not_carried_out_on_evidence_older_than_it_allows) {
    Room room;
    room.options.default_freshness = Duration{50};
    room.open();
    const auto look = [&](std::uint64_t generation) {
        RC_REQUIRE_OK(room.engine->observe(AdapterObservation{Domain::Power, generation, "meter", "feed",
                                                              Reading::flag(true), room.clock.now(), power(), false}));
    };
    look(1);
    PlanDefinition named = room.definition({step(1, "named")});
    named.freshness_requirements.emplace(Domain::Power, Duration{100});
    // What the authority shows belongs to the state the meter reads by then.
    room.desk.on_dispatch["named"] = room.desk.on_dispatch["unnamed"] = [](const Request& request) {
        return done(request, 2);
    };
    const ExecutionId first = RC_REQUIRE_OK(room.engine->start_execution(room.publish(named)));
    const ExecutionId second = room.start({step(2, "unnamed")});
    room.clock.advance(Duration{101});
    room.tick();
    RC_REQUIRE_EQ(room.desk.dispatched.size(), std::size_t{0});
    look(2);
    room.tick();
    RC_REQUIRE_EQ(room.lifecycle(first), std::string{"complete"});
    RC_REQUIRE_EQ(room.lifecycle(second), std::string{"complete"});
}

// The number of attempts of one execution is bounded.
RC_TEST(an_execution_stops_at_its_attempt_limit) {
    Room room;
    room.options.max_attempts_per_step = 5;
    room.options.max_attempts_per_execution = 2;
    room.open();
    room.desk.on_dispatch["no"] = [](const Request&) { return AdapterResponse::refused("no"); };
    const ExecutionId execution = room.start({step(1, "no")});
    room.tick(8);
    RC_REQUIRE_EQ(room.desk.times_dispatched("no"), std::size_t{2});
    RC_REQUIRE_EQ(room.lifecycle(execution), std::string{"blocked"});
}

// "Memory can never be ahead of durable state."
RC_TEST(nothing_is_shown_that_the_log_refused) {
    Room room;
    room.open();
    room.tape.appends_left = 0;
    RC_REQUIRE(!room.engine
                    ->observe(AdapterObservation{Domain::Power, 1, "meter", "feed", Reading::flag(true), TimePoint{},
                                                 power(), false})
                    .has_value());
    RC_REQUIRE_EQ(room.engine->observations(Domain::Power).size(), std::size_t{0});

    Room other;
    other.open();
    const ExecutionId execution = other.start({step(1, "do")});
    // The commit, the step and the observation are taken, the outcome is not.
    other.tape.appends_left = 3;
    RC_REQUIRE(!other.engine->tick().has_value());
    RC_REQUIRE_EQ(std::string{to_string(other.view(execution).attempts.front().status)}, std::string{"pending"});
}

// Bounded evidence keeps what is current, in whatever order it arrived.
RC_TEST(old_evidence_does_not_push_out_current_evidence) {
    ObservationStore store{4};
    const auto present = [&](std::uint64_t id, std::uint64_t generation, const char* key) {
        IdAllocator allocator{id};
        const Observation observation{EvidenceId{*allocator.allocate(IdKind::Evidence)},
                                      Domain::Power,
                                      generation,
                                      ObservationSource::Adapter,
                                      "meter",
                                      key,
                                      Reading::count(generation),
                                      TimePoint{generation},
                                      power(),
                                      false};
        RC_REQUIRE(store.accept(observation).accepted);
    };
    present(1, 9, "feed");
    for (std::uint64_t i = 0; i < 4; ++i) {
        present(10 + i, 1 + i, "feed");
    }
    const auto feed = store.view(Domain::Power).find("feed");
    RC_REQUIRE(feed.has_value() && *feed == Reading::count(9));
}

// The worker runs when the options ask for it, a stop does not wait for the
// interval, and two callers may stop it at once.
RC_TEST(the_worker_option_starts_the_worker_and_a_stop_does_not_wait_for_the_interval) {
    Room room;
    room.options.worker_enabled = true;
    room.options.worker_interval = Duration{4000000000ull};
    room.open();
    RC_REQUIRE(room.engine->worker_running());
    const ExecutionId execution = room.start({step(1, "do")});
    (void)execution;
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto begun = std::chrono::steady_clock::now();
    std::thread first([&] { room.engine->stop_worker(); });
    std::thread second([&] { room.engine->stop_worker(); });
    first.join();
    second.join();
    const auto taken = std::chrono::steady_clock::now() - begun;
    RC_REQUIRE(!room.engine->worker_running());
    RC_REQUIRE_MSG(taken < std::chrono::milliseconds(3000), "the stop waited for the interval of the worker");
}
