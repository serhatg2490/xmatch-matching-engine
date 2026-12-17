// Differential run on detail::Engine with a structural invariant check after every op.

#include <gtest/gtest.h>

#include <string>

#include "differential_support.hpp"
#include "engine/engine.hpp"
#include "engine_invariants.hpp"
#include "test_helpers.hpp"

using namespace xmatch;
using namespace xmatch::test;
using namespace xmatch::test::diff;

namespace {

constexpr int kFullCheckEvery = 512; // pool scan is O(pool size)

class InternalDifferentialTest : public ::testing::TestWithParam<Profile> {};

TEST_P(InternalDifferentialTest, InvariantsHoldAfterEveryOp) {
    const Profile& p = GetParam();
    RecordingListener listener;
    detail::Engine engine{&listener};
    ASSERT_EQ(engine.configure(kInstruments.data(), kInstruments.size(), p.max_orders), ConfigureResult::kOk);
    ASSERT_EQ(check_invariants(engine, /*full=*/true), "");
    RefModel model(kInstruments, p.max_orders);
    OpGenerator gen(p, model);
    Coverage coverage;

    for (int i = 0; i < p.ops; ++i) {
        const Op op = gen.next();
        const ApiCallStatus status = apply(engine, model, op);
        const std::string where = "seed " + std::to_string(p.seed) + ", op #" + std::to_string(i) + ": " + describe(op);
        ASSERT_EQ(status, ApiCallStatus::kOk) << where;
        ASSERT_EQ(listener.events, model.events) << where;
        const bool full = i % kFullCheckEvery == 0 || i == p.ops - 1;
        ASSERT_EQ(check_invariants(engine, full), "") << where;

        coverage.add(listener.events);
        listener.events.clear();
        model.events.clear();
    }
    coverage.expect_exercised(p.expect_capacity);
}

INSTANTIATE_TEST_SUITE_P(Profiles, InternalDifferentialTest,
                         ::testing::Values(Profile{"wide", 11, 50'000, 1u << 16, 120, false},
                                           Profile{"tight", 13, 50'000, 1u << 16, 3, false},
                                           Profile{"capacity", 15, 4'000, 400, 10, true}),
                         profile_name);

} // namespace
