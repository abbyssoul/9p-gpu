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
 * 9p-gpud unit tests: all faults of test/lyingWorker.cpp that cost a context
 *	@file		test/faults.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_TEST_FAULTS_HPP
#define GPUD_TEST_FAULTS_HPP

#include <array>


namespace gpud::test {

/// Each shows when a context was started, and at the latest when it was asked to allocate, free, and run twice.
constexpr auto Faults = std::to_array<char const*>({
	"says-nothing",
	"exits",
	"crashes",
	"closes-socket",
	"empty",
	"other-magic",
	"other-version",
	"other-kind",
	"reserved",
	"unused-value",
	"request-number",
	"status",
	"no-memory",
	"buffer-too-large",
	"short",
	"long",
	"done-first",
	"finished-first",
	"run-first",
	"floods",
	"ready-twice",
	"ready-and-exits",
	"leaves-child",
	"unasked",
	"answers-never",
	"answers-exits",
	"answers-then-exits",
	"answers-twice",
	"answers-other-number",
	"answers-huge-number",
	"answers-first-number",
	"answers-odd-status",
	"answers-negative-status",
	"answers-value",
	"answers-refuses-free",
	"finishes-unasked",
	"finishes-never",
	"finishes-early",
	"finishes-then-exits",
	"finishes-twice",
	"finishes-second-first",
	"finishes-other-number",
	"finishes-odd-status",
	"finishes-value",
	"finishes-backwards",
});

}  // End of namespace gpud::test
#endif  // GPUD_TEST_FAULTS_HPP
