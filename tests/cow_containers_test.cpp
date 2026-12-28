#include <lci/core/cow_containers.h>

#include <gtest/gtest.h>

#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace lci {
namespace {

std::map<int, std::string> sorted(const CowMap<int, std::string>& map) {
    return {map.begin(), map.end()};
}

TEST(CowMapTest, AgreesWithAPlainMapAndLeavesCopiesAlone) {
    std::mt19937 random(7);
    CowMap<int, std::string> map;
    std::map<int, std::string> plain;
    std::vector<std::pair<CowMap<int, std::string>, std::map<int, std::string>>>
        generations;
    for (int step = 0; step < 20'000; ++step) {
        const int key = static_cast<int>(random() % 3000);
        switch (random() % 4) {
            case 0:
                EXPECT_EQ(map.erase(key), plain.erase(key));
                break;
            case 1:
                if (std::string* value = map.find_mutable(key)) {
                    value->push_back('x');
                    plain.at(key).push_back('x');
                } else {
                    EXPECT_FALSE(plain.contains(key));
                }
                break;
            default:
                map[key] = std::to_string(step);
                plain[key] = std::to_string(step);
        }
        ASSERT_EQ(map.size(), plain.size());
        ASSERT_EQ(map.contains(key), plain.contains(key));
        if (step % 2500 == 0) generations.emplace_back(map, plain);
    }
    EXPECT_EQ(sorted(map), plain);
    for (const auto& [copy, expected] : generations) {
        EXPECT_EQ(sorted(copy), expected);
    }
}

TEST(CowMapTest, AWriteAfterACopyLeavesTheOtherChunksShared) {
    CowMap<int, int> before;
    for (int i = 0; i < 10'000; ++i) before[i] = i;
    CowMap<int, int> after = before;
    after[5] = -1;
    const auto [used, shared] = after.chunks_shared_with(before);
    EXPECT_GT(used, 100u);
    EXPECT_EQ(shared, used - 1);
    EXPECT_EQ(before.find(5)->second, 5);
    EXPECT_EQ(after.find(5)->second, -1);
}

// The original of a copy may be written too, and the copy must not see it.
TEST(CowMapTest, TheOriginalCanStillBeWritten) {
    CowMap<int, int> original;
    original[1] = 1;
    const CowMap<int, int> copy = original;
    original[1] = 2;
    EXPECT_EQ(copy.find(1)->second, 1);
}

TEST(CowMapTest, FindsAStringByItsView) {
    CowMap<std::string, int> map;
    EXPECT_EQ(map.find(std::string_view("a")), map.end());
    map[std::string_view("a")] = 1;
    ASSERT_NE(map.find(std::string_view("a")), map.end());
    EXPECT_EQ(map.find("a")->second, 1);
}

TEST(CowVectorTest, AWriteAfterACopyLeavesTheOtherChunksShared) {
    CowVector<int> before;
    for (int i = 0; i < 1'000; ++i) before.push_back(i);
    CowVector<int> after = before;
    after.mutable_at(500) = -1;
    const auto [used, shared] = after.chunks_shared_with(before);
    EXPECT_EQ(shared, used - 1);
    EXPECT_EQ(before[500], 500);
    EXPECT_EQ(after[500], -1);
}

TEST(CowVectorTest, PushesAndPopsAcrossChunks) {
    CowVector<std::string> vector;
    for (int i = 0; i < 100; ++i) vector.push_back(std::to_string(i));
    const CowVector<std::string> copy = vector;
    for (int i = 0; i < 70; ++i) vector.pop_back();
    vector.push_back("new");
    EXPECT_EQ(vector.size(), 31u);
    EXPECT_EQ(vector.back(), "new");
    EXPECT_EQ(std::vector<std::string>(copy.begin(), copy.end()).size(), 100u);
    EXPECT_EQ(copy[30], "30");
}

}  // namespace
}  // namespace lci
