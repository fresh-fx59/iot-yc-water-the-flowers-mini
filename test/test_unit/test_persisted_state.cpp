#include <unity.h>
#include "PersistedState.h"

static void test_persisted_state_round_trip() {
    PersistedState s{1714723200, 1715068800, true, 3, 1714809600};
    String json = PersistedState::toJson(s);
    PersistedState r;
    TEST_ASSERT_TRUE(PersistedState::fromJson(json.c_str(), r));
    TEST_ASSERT_EQUAL_INT64(1714723200, r.last_run_unix);
    TEST_ASSERT_EQUAL_INT64(1715068800, r.next_run_unix);
    TEST_ASSERT_TRUE(r.overflow_latched);
    TEST_ASSERT_EQUAL_INT(3, r.consecutive_skips_wet);
    TEST_ASSERT_EQUAL_INT64(1714809600, r.last_exercise_unix);
}

static void test_persisted_state_defaults() {
    PersistedState d = PersistedState::defaults();
    TEST_ASSERT_EQUAL_INT64(0, d.last_run_unix);
    TEST_ASSERT_EQUAL_INT64(0, d.next_run_unix);
    TEST_ASSERT_FALSE(d.overflow_latched);
    TEST_ASSERT_EQUAL_INT(0, d.consecutive_skips_wet);
    TEST_ASSERT_EQUAL_INT64(0, d.last_exercise_unix);
}

static void test_persisted_state_rejects_garbage() {
    PersistedState r;
    TEST_ASSERT_FALSE(PersistedState::fromJson("garbage", r));
    TEST_ASSERT_FALSE(PersistedState::fromJson("{}", r));
}

static void test_persisted_state_loads_old_json_without_last_exercise() {
    // Migration: existing /state.json on deployed devices was written by
    // v1.2.7 (no last_exercise_unix field). v1.2.8 must accept it and
    // default the missing field to 0.
    const char* old = "{\"last_run_unix\":1714723200,"
                      "\"next_run_unix\":1715068800,"
                      "\"overflow_latched\":false,"
                      "\"consecutive_skips_wet\":0}";
    PersistedState r;
    TEST_ASSERT_TRUE(PersistedState::fromJson(old, r));
    TEST_ASSERT_EQUAL_INT64(1714723200, r.last_run_unix);
    TEST_ASSERT_EQUAL_INT64(0, r.last_exercise_unix);
}

void register_persisted_state_tests() {
    RUN_TEST(test_persisted_state_round_trip);
    RUN_TEST(test_persisted_state_defaults);
    RUN_TEST(test_persisted_state_rejects_garbage);
    RUN_TEST(test_persisted_state_loads_old_json_without_last_exercise);
}
