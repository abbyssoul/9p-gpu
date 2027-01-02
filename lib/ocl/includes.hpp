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
 * lib9pgpu-ocl: files that a program includes, which only this computer has
 *	@file		includes.hpp
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_OCL_INCLUDES_HPP
#define NINEPGPU_OCL_INCLUDES_HPP

#include <functional>
#include <map>
#include <string>
#include <vector>


namespace ninepgpu::ocl {

/// Options of the compiler, of which this computer needs some and the server the rest.
struct BuildOptions {
	std::vector<std::string>		   directories{};  //!< Of -I
	std::map<std::string, std::string> macros{};  //!< Of -D, with their values
	std::string						   rest{};  //!< All but -I
};

/// Words can have quotes, as in `-I "/a directory"`.
BuildOptions readOptions(std::string const& options);

/// Texts that the program has for names, before files. See clCompileProgram.
using Headers = std::map<std::string, std::string, std::less<>>;

/**
 * Put files in the place of `#include` lines, as the compiler of the server can not read them. This is done whatever
 * the conditions around it are, which then hold for what is in the files. `#include NAME(DIRECTORY/file)` is understood
 * if -D defines the words in it. What is not found stays as it is, and the compiler complains.
 */
std::string withIncludes(std::string const& source, BuildOptions const& options, Headers const& headers = {});

}  // End of namespace ninepgpu::ocl
#endif  // NINEPGPU_OCL_INCLUDES_HPP
