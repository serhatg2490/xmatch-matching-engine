// Randomized differential test: engine (through the .so) vs. RefModel.

#include <gtest/gtest.h>

#include <string>

#include "differential_support.hpp"
#include "test_helpers.hpp"

using namespace xmatch;
using namespace xmatch::test;
using namespace xmatch::test::diff;

namespace {

class DifferentialTest : public ::testing::TestWithParam<Profile> {};

TEST_P(DifferentialTest, MatchesReferenceModel) {
    const Profile& p = GetParam();
    RecordingListener listener;
    EngineHandle engine(&listener);
    ASSERT_EQ(engine->configure(kInstruments.data(), kInstruments.size(), p.max_orders), ConfigureResult::kOk);
    RefModel model(kInstruments, p.max_orders);
    OpGenerator gen(p, model);
    Coverage coverage;

    for (int i = 0; i < p.ops; ++i) {
        const Op op = gen.next();
        const ApiCallStatus status = apply(engine.raw(), model, op);
        const std::string where = "seed " + std::to_string(p.seed) + ", op #" + std::to_string(i) + ": " + describe(op);
        ASSERT_EQ(status, ApiCallStatus::kOk) << where;
        ASSERT_EQ(listener.events, model.events) << where;
        ASSERT_TRUE(tob_matches(engine.raw(), model)) << where;

        coverage.add(listener.events);
        listener.events.clear();
        model.events.clear();
    }
    coverage.expect_exercised(p.expect_capacity);
}

INSTANTIATE_TEST_SUITE_P(Profiles, DifferentialTest,
                         ::testing::Values(Profile{"wide", 1, 100'000, 1u << 18, 120, false},
                                           Profile{"wide", 2, 100'000, 1u << 18, 120, false},
                                           Profile{"tight", 3, 100'000, 1u << 18, 3, false},
                                           Profile{"tight", 4, 100'000, 1u << 18, 3, false},
                                           Profile{"capacity", 5, 4'000, 400, 10, true},
                                           Profile{"capacity", 6, 4'000, 400, 10, true}),
                         profile_name);

} // namespace
