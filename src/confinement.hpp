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
 * 9p-gpud and 9p-gpu-worker: what a worker can reach
 *	@file		confinement.hpp
 ******************************************************************************/
#pragma once
#ifndef GPUD_CONFINEMENT_HPP
#define GPUD_CONFINEMENT_HPP


namespace gpud {

/// Version of Landlock that this kernel has, or 0 if it has none. From 4 on it can deny TCP, and from 6 on signals and
/// abstract sockets to other processes.
int landlockVersion() noexcept;

/**
 * Take all from this process that a driver of a GPU does not need: other files of the user, TCP, and other processes.
 * It can not be undone. Threads that are made later are confined too, but not those that there are.
 *
 * What stays: libraries, programs and settings of drivers, devices of GPUs, what the kernel tells about the computer,
 * and one directory to write to.
 * @param directory For caches and temporary files. The daemon has made it.
 * @return False if that is not possible.
 */
bool confineProcess(char const* directory) noexcept;

}  // End of namespace gpud
#endif  // GPUD_CONFINEMENT_HPP
