/*
 *  Copyright 2027 Ivan Ryabov
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 */
/*******************************************************************************
 * 9p-gpud unit tests: numbers of files
 *	@file		test/test_nodeId.cpp
 ******************************************************************************/
#include "nodeId.hpp"

#include <gtest/gtest.h>

#include <array>
#include <random>
#include <set>

using namespace Solace;
using namespace gpud;


namespace {

/// The table in docs/architecture.md. Clients can keep these, so they must not change.
struct Row {
	NodeKind kind;
	uint32	 number;
	bool	 hasContext;
	bool	 hasItem;
	uint32	 firstItem{0};
};

constexpr auto Table = std::to_array<Row>({
	{NodeKind::ShareRoot, 1, false, false},		{NodeKind::Version, 2, false, false},
	{NodeKind::Info, 3, false, false},			{NodeKind::Stats, 4, false, false},
	{NodeKind::Clone, 5, false, false},			{NodeKind::CtxDir, 6, false, false},
	{NodeKind::CtxRoot, 7, true, false},		{NodeKind::CtxCtl, 8, true, false},
	{NodeKind::CtxStatus, 9, true, false},		{NodeKind::MemDir, 10, true, false},
	{NodeKind::MemBuf, 11, true, true, 1},		{NodeKind::ProgDir, 12, true, false},
	{NodeKind::ProgRoot, 13, true, true, 1},	{NodeKind::ProgSource, 14, true, true, 1},
	{NodeKind::ProgBuild, 15, true, true, 1},	{NodeKind::ProgLog, 16, true, true, 1},
	{NodeKind::QueueDir, 17, true, false},		{NodeKind::QueueRoot, 18, true, true, 0},
	{NodeKind::QueueCtl, 19, true, true, 0},	{NodeKind::QueueSubmit, 20, true, true, 0},
	{NodeKind::QueueFence, 21, true, true, 0},	{NodeKind::QueueEvents, 22, true, true, 0},
	{NodeKind::ProgKernels, 23, true, true, 1},
});

static_assert(NodeId{NodeKind::MemBuf, 2, 3}.toFileId() == (11ULL << 51 | 2ULL << 25 | 3));
static_assert(!NodeId::fromFileId(0));

}  // anonymous namespace


TEST(TestNodeId, isDifferentForAllFiles) {
	auto all   = std::set<uint64>{};
	auto count = size_t{0};
	for (auto const& row : Table) {
		for (auto const context : {0U, 1U, 2U, NodeId::MaxContext, NodeId::MaxContext + 1, ~0U}) {
			for (auto const item : {0U, 1U, 2U, NodeId::MaxItem, NodeId::MaxItem + 1, ~0U}) {
				SCOPED_TRACE(::testing::Message() << row.number << ' ' << context << ' ' << item);
				auto const id		= NodeId{row.kind, context, item};
				auto const isRight	= row.hasContext ? context >= 1 && context <= NodeId::MaxContext : context == 0;
				auto const isInside = row.hasItem ? item >= row.firstItem && item <= NodeId::MaxItem : item == 0;
				ASSERT_EQ(isRight && isInside, id.isValid());
				if (!id.isValid()) {
					EXPECT_ANY_THROW(static_cast<void>(id.toFileId())) << "It would be that of another file";
					continue;
				}

				auto const fileId = id.toFileId();
				EXPECT_NE(0U, fileId);
				EXPECT_EQ(0U, fileId >> 56);
				EXPECT_EQ(row.number, fileId >> 51);
				auto const found = NodeId::fromFileId(fileId);
				ASSERT_TRUE(found);
				EXPECT_EQ(id, *found);
				all.insert(fileId);
				++count;
			}
		}
	}
	EXPECT_EQ(count, all.size());
	EXPECT_EQ(6U + 3U * (6 + 6 * 3 + 5 * 4), count) << "This did not test all";
}


TEST(TestNodeId, knowsNoOtherNumbers) {
	for (auto const number : {uint64{0}, uint64{1}, uint64{23} << 51 | 1 << 25, uint64{31} << 51, uint64{1} << 56,
							  uint64{1} << 56 | uint64{1} << 51, ~uint64{0}}) {
		EXPECT_FALSE(NodeId::fromFileId(number)) << number;
	}

	auto random = std::mt19937_64{1};
	auto known	= 0;
	for (auto i = 0; i < 100'000; ++i) {
		auto const number = random() >> (random() % 16);
		if (auto const id = NodeId::fromFileId(number)) {
			ASSERT_EQ(number, (*id).toFileId());
			++known;
		}
	}
	EXPECT_LT(1000, known);
}
