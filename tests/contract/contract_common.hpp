// Recovery Coordinator - what the contract cases share.
#ifndef RECOVERY_CONTRACT_COMMON_HPP
#define RECOVERY_CONTRACT_COMMON_HPP

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "recovery/adapters/synthetic.hpp"
#include "recovery/engine.hpp"
#include "recovery/fileio.hpp"
#include "recovery/journal.hpp"
#include "recovery/json.hpp"
#include "recovery/ports.hpp"
#include "test.hpp"

namespace contract {

using namespace recovery;

/// A durable log in memory that can be read, copied and made to fail.
class Tape final : public DurableLog {
public:
    std::vector<JournalRecord> records{};
    /// The number of further appends that succeed.
    std::uint64_t appends_left{~std::uint64_t{0}};

    [[nodiscard]] Result<std::uint64_t> append_record(RecordKind kind, std::string_view payload) override {
        if (appends_left == 0) {
            failed_ = true;
            return errors::persistence("tape.full", "the medium takes no more records");
        }
        --appends_left;
        JournalRecord record;
        record.sequence = records.size() + 1;
        record.kind = kind;
        record.payload.assign(payload);
        records.push_back(record);
        return record.sequence;
    }
    [[nodiscard]] std::uint64_t last_sequence() const override { return records.size(); }
    [[nodiscard]] bool poisoned() const override { return failed_; }
    [[nodiscard]] Result<std::vector<JournalRecord>> read_records() const override { return records; }

    [[nodiscard]] std::size_t count(RecordKind kind) const {
        std::size_t found = 0;
        for (const JournalRecord& record : records) {
            found += record.kind == kind ? 1 : 0;
        }
        return found;
    }

private:
    bool failed_{false};
};

[[nodiscard]] inline AuthorityRef power() { return AuthorityRef{"power", "instance-1", 1, Digest::of("power-1")}; }

/// The answer of an authority that did what it was asked and shows it.
[[nodiscard]] inline AdapterResponse done(const Request& request, std::uint64_t generation = 1) {
    AdapterResponse response = AdapterResponse::completed("done");
    response.add_observation(AdapterObservation{Domain::Power, generation, "desk", "effect", Reading::flag(true),
                                                TimePoint{}, power(), false});
    EffectAssessment assessment;
    assessment.status = EffectStatus::Verified;
    assessment.expectation = request.binding_digest();
    assessment.observed = request.binding_digest();
    assessment.authority = power();
    assessment.detail = "confirmed";
    response.add_assessment(std::move(assessment));
    return response;
}

/// An adjacent authority that keeps the operations it carried out by their key
/// and answers a question about a key from that list.
class Desk final : public AdjacentAuthorityPort {
public:
    using Answer = std::function<Result<AdapterResponse>(const Request&)>;
    /// What an operation answers instead of being carried out.
    std::map<std::string, Answer> on_dispatch{};
    std::map<std::string, Answer> on_inspect{};
    std::vector<std::string> dispatched{};
    std::vector<std::string> inspected{};
    std::map<std::string, int> carried_out{};

    [[nodiscard]] std::string authority_name() const override { return "desk"; }
    [[nodiscard]] Result<AdapterResponse> dispatch(const Request& request) override {
        dispatched.push_back(request.operation());
        const auto scripted = on_dispatch.find(request.operation());
        if (scripted != on_dispatch.end()) {
            return scripted->second(request);
        }
        ++carried_out[request.idempotency_key()];
        return done(request);
    }
    [[nodiscard]] Result<AdapterResponse> inspect(const Request& request) override {
        inspected.push_back(request.operation());
        const auto scripted = on_inspect.find(request.operation());
        if (scripted != on_inspect.end()) {
            return scripted->second(request);
        }
        if (carried_out.count(request.idempotency_key()) == 0) {
            return AdapterResponse::unknown("no record of the key");
        }
        return done(request);
    }
    [[nodiscard]] Result<AdapterResponse> observe(const Request&, Domain) override {
        return errors::unsupported("desk.observe", "not used");
    }
    [[nodiscard]] Result<AuthorityRef> current_authority(Domain) const override { return power(); }

    [[nodiscard]] std::size_t times_dispatched(const std::string& operation) const {
        std::size_t found = 0;
        for (const std::string& name : dispatched) {
            found += name == operation ? 1 : 0;
        }
        return found;
    }
};

[[nodiscard]] inline StepId step_id(std::uint64_t counter) {
    IdAllocator allocator{counter};
    return StepId{*allocator.allocate(IdKind::Step)};
}

/// A step that requests one operation. With an undo operation it is compensable.
[[nodiscard]] inline StepSpec step(std::uint64_t counter, const std::string& operation, const std::string& undo = {},
                                   std::vector<Dependency> after = {}) {
    StepSpec spec;
    spec.id = step_id(counter);
    spec.name = operation.empty() ? "look" : operation;
    spec.depends_on = std::move(after);
    RequestBinding binding;
    binding.step = spec.id;
    binding.binding = 1;
    binding.domain = Domain::Power;
    binding.operation = operation;
    binding.parameters = "{}";
    if (!operation.empty()) {
        spec.requests.push_back(binding);
    }
    if (!undo.empty()) {
        spec.compensable = true;
        binding.operation = undo;
        spec.compensation_requests.push_back(binding);
    }
    return spec;
}

[[nodiscard]] inline Dependency after(std::uint64_t counter, EdgeOutcome outcome = EdgeOutcome::AwaitVerified) {
    return Dependency{step_id(counter), outcome};
}

/// One coordinator over a tape, a desk and a clock that all outlive it.
struct Room {
    Tape tape{};
    Desk desk{};
    FixedClock clock{TimePoint{1000}};
    Engine::Options options{};
    std::unique_ptr<Engine> engine{};
    std::uint64_t epoch{0};

    /// A new incarnation over whatever the tape holds.
    RecoveryReport open() {
        engine.reset();
        engine = std::make_unique<Engine>(tape, desk, clock, options);
        ++epoch;
        RecoveryReport report = RC_REQUIRE_OK(engine->open(Epoch{epoch}, "incarnation-" + std::to_string(epoch)));
        RC_REQUIRE_OK(engine->accept_authority(Domain::Power, power()));
        return report;
    }

    [[nodiscard]] PlanDefinition definition(std::vector<StepSpec> steps, const std::string& name = "plan") const {
        PlanDefinition plan;
        plan.name = name;
        plan.scope = "room";
        plan.steps = std::move(steps);
        plan.authority_requirements.emplace(Domain::Power, power());
        return plan;
    }

    PlanId publish(const PlanDefinition& plan) {
        const PlanId id = RC_REQUIRE_OK(engine->propose_plan(plan));
        RC_REQUIRE_OK(engine->publish_plan(id));
        return id;
    }

    ExecutionId start(std::vector<StepSpec> steps) {
        return RC_REQUIRE_OK(engine->start_execution(publish(definition(std::move(steps)))));
    }

    void tick(int times = 1) {
        for (int i = 0; i < times; ++i) {
            RC_REQUIRE_OK(engine->tick());
        }
    }

    [[nodiscard]] ExecutionView view(const ExecutionId& id) const {
        const auto found = engine->execution(id);
        RC_REQUIRE_MSG(found.has_value(), "the execution is unknown");
        return *found;
    }
    [[nodiscard]] std::string lifecycle(const ExecutionId& id) const {
        return std::string{to_string(view(id).lifecycle)};
    }
    [[nodiscard]] std::string state(const ExecutionId& id, std::uint64_t counter) const {
        return std::string{to_string(view(id).steps.at(step_id(counter)))};
    }
};

/// A folder of its own for one case, removed with everything in it.
class Folder {
public:
    explicit Folder(const std::string& label) {
        const char* base = std::getenv("OSDCM_TEST_TMP");
        const std::filesystem::path root =
            base == nullptr ? std::filesystem::temp_directory_path() : std::filesystem::path{base};
        for (int i = 0; path_.empty(); ++i) {
            const std::filesystem::path candidate =
                root / ("rc-contract-" + label + "-" + std::to_string(fileio::crc32c(label.data(), label.size())) +
                        "-" + std::to_string(i));
            std::error_code failure;
            if (std::filesystem::create_directories(candidate, failure)) {
                path_ = candidate;
            }
            RC_REQUIRE_MSG(!failure && i < 100000, "no folder for the case: " + failure.message());
        }
    }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }
    /// The UTF-8 text the library takes for a path.
    [[nodiscard]] std::string file(const std::u8string& name) const {
        const std::u8string text = (path_ / name).u8string();
        return std::string(text.begin(), text.end());
    }

private:
    std::filesystem::path path_{};
};

[[nodiscard]] inline std::string slurp(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::ostringstream content;
    content << stream.rdbuf();
    return content.str();
}

}  // namespace contract

#endif  // RECOVERY_CONTRACT_COMMON_HPP
