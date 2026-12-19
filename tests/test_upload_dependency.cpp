#include <catch_amalgamated.hpp>
#include "../src/rendering/upload_dependency.hpp"

using namespace wowee::rendering;

TEST_CASE("async upload routing keeps cross-queue host waits", "[upload]") {
    for (bool second : {false, true}) {
        const auto same = uploadOrder(second, false, false);
        CHECK_FALSE(same.secondQueue);
        CHECK_FALSE(same.waitOnHost);
        const auto requested = uploadOrder(second, true, false);
        CHECK(requested.secondQueue == second);
        CHECK(requested.waitOnHost == second);
        CHECK(uploadOrder(second, false, true).waitOnHost);
        CHECK(uploadOrder(second, true, true).waitOnHost);
    }
}

TEST_CASE("upload writes are published to every consumer of the graphics queue", "[upload]") {
    const auto barrier = uploadDependency();
    CHECK(barrier.sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    CHECK(barrier.srcStageMask == VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT);
    CHECK(barrier.srcAccessMask == VK_ACCESS_2_TRANSFER_WRITE_BIT);
    CHECK(barrier.dstStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    CHECK((barrier.dstAccessMask & VK_ACCESS_2_MEMORY_READ_BIT) != 0);
    CHECK((barrier.dstAccessMask & VK_ACCESS_2_MEMORY_WRITE_BIT) != 0);
}
