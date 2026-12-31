// This file is part of AgentC.
//
// AgentC is free software: you can redistribute it and/or modify
// it under the terms of the GNU Lesser General Public License as
// published by the Free Software Foundation, either version 3 of
// the License, or (at your option) any later version.
//
// AgentC is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU Lesser General Public License for more details.
//
// You should have received a copy of the GNU Lesser General Public
// License along with AgentC. If not, see <https://www.gnu.org/licenses/>.

#include <gtest/gtest.h>
#include "core/container.h"
#include <iostream>
#include <vector>

using namespace std;

TEST(CLLTest, Creation) {
    SlabId sid = Allocator<CLL<int>>::getAllocator().allocate();
    CPtr<CLL<int>> list(sid);
    
    // Default CLL has data=nullptr
    EXPECT_FALSE(bool(list->data));
    
    // Link to self
    // We need to access private members for thorough testing or trust public API
    // Since lnk is private, we rely on public methods like get/put
}

TEST(CLLTest, StoreAndRetrieve) {
    // Create root (sentinel)
    SlabId rootSid = Allocator<CLL<int>>::getAllocator().allocate();
    CPtr<CLL<int>> root(rootSid);
    
    // Create Item 1
    SlabId item1Sid = Allocator<CLL<int>>::getAllocator().allocate(10);
    CPtr<CLL<int>> item1(item1Sid);
    
    // Store
    root->store(item1);
    
    // Retrieve (get next)
    CPtr<CLL<int>> next = &root->get(true);
    ASSERT_TRUE(bool(next));
    ASSERT_TRUE(bool(next->data));
    EXPECT_EQ(*next->data, 10);
    
    // Remove
    root->remove(true);
    root->clearRing();
}

TEST(CLLTest, FreshInsertionEraseAndEndpointData) {
    auto root = CPtr<CLL<int>>::make();
    EXPECT_FALSE(root->endpointData());
    auto first = CPtr<CLL<int>>::make(1);
    root->storeFresh(first);
    ASSERT_TRUE(root->endpointData());
    EXPECT_EQ(*root->endpointData(), 1);
    auto victim = CPtr<CLL<int>>::make(2);
    root->storeFresh(victim, true);
    auto third = CPtr<CLL<int>>::make(3);
    root->storeFresh(third, false);
    EXPECT_EQ(*root->endpointData(true), 2);
    EXPECT_EQ(*root->endpointData(false), 3);

    root->erase(true);
    ASSERT_TRUE(victim);
    EXPECT_EQ(*victim->data, 2);
    EXPECT_FALSE(victim->endpointData(true));
    EXPECT_FALSE(victim->endpointData(false));
    ASSERT_TRUE(root->endpointData(true));
    EXPECT_EQ(*root->endpointData(true), 1);
    root->erase(false);
    EXPECT_EQ(*root->endpointData(false), 1);
    root->erase(true);
    EXPECT_FALSE(root->endpointData(true));
    EXPECT_FALSE(root->endpointData(false));
    root->clearRing();
}

TEST(CLLTest, RemoveLeavesNodeReusable) {
    auto root = CPtr<CLL<int>>::make();
    auto node = CPtr<CLL<int>>::make(7);
    root->store(node);
    root->remove(true);
    EXPECT_FALSE(root->endpointData(true));
    EXPECT_EQ(*node->data, 7);
    root->store(node);
    ASSERT_TRUE(root->endpointData(true));
    EXPECT_EQ(*root->endpointData(true), 7);
    EXPECT_EQ(*root->endpointData(false), 7);
    root->clearRing();
}

TEST(CLLTest, ForEachFollowsLinksAfterCallbackMutation) {
    auto root = CPtr<CLL<int>>::make();
    auto first = CPtr<CLL<int>>::make(1);
    auto second = CPtr<CLL<int>>::make(2);
    auto third = CPtr<CLL<int>>::make(3);
    root->store(first);
    root->store(second);
    root->store(third);
    std::vector<int> seen;
    root->forEach([&](CPtr<int>& value) {
        seen.push_back(*value);
        if (*value == 3) root->erase(false);
    });
    EXPECT_EQ(seen, (std::vector<int>{3, 2}));
    std::vector<int> reverseSeen;
    root->forEach([&](CPtr<int>& value) { reverseSeen.push_back(*value); }, false);
    EXPECT_EQ(reverseSeen, (std::vector<int>{2, 3}));
    root->clearRing();
}

TEST(CLLTest, ClearRingReturnsLiveSlotCountToBaseline) {
    auto& allocator = Allocator<CLL<int>>::getAllocator();
    const auto baseline = allocator.getStats().liveSlotCount;
    {
        auto root = CPtr<CLL<int>>::make();
        auto one = CPtr<CLL<int>>::make(1);
        auto two = CPtr<CLL<int>>::make(2);
        auto three = CPtr<CLL<int>>::make(3);
        root->storeFresh(one);
        root->storeFresh(two);
        root->storeFresh(three);
        root->clearRing();
    }
    EXPECT_EQ(allocator.getStats().liveSlotCount, baseline);
}

TEST(AATreeTest, AddAndFind) {
    // Create root
    SlabId rootSid = Allocator<AATree<int>>::getAllocator().allocate();
    CPtr<AATree<int>> root(rootSid);
    
    CPtr<int> val1(100);
    CPtr<int> val2(200);
    
    root->add("key1", val1);
    root->add("key2", val2);
    
    auto found1 = root->find("key1");
    ASSERT_TRUE(bool(found1));
    EXPECT_EQ(*found1->data, 100);
    
    auto found2 = root->find("key2");
    ASSERT_TRUE(bool(found2));
    EXPECT_EQ(*found2->data, 200);
    
    auto notFound = root->find("key3");
    EXPECT_FALSE(bool(notFound));
}