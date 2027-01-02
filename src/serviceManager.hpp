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
 * 9p-gpud: systemd
 *	@file		serviceManager.hpp
 *	@brief		Tells the service manager that the daemon is ready, or ends.
 ******************************************************************************/
#pragma once
#ifndef GPUD_SERVICEMANAGER_HPP
#define GPUD_SERVICEMANAGER_HPP

#include <solace/stringView.hpp>


namespace gpud {

/**
 * Tell a service manager such as systemd about the daemon, as sd_notify does. Does nothing if there is none.
 * @param message Such as "READY=1".
 */
void notifyServiceManager(Solace::StringView message) noexcept;

}  // End of namespace gpud
#endif  // GPUD_SERVICEMANAGER_HPP
