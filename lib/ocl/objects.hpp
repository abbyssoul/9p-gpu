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
 * lib9pgpu-ocl: what OpenCL's handles point to
 *	@file		objects.hpp
 ******************************************************************************/
#pragma once
#ifndef NINEPGPU_OCL_OBJECTS_HPP
#define NINEPGPU_OCL_OBJECTS_HPP

#include <CL/cl_icd.h>

#include "clientConfig.hpp"
#include "gpu.hpp"

#include <solace/utils.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>


namespace ninepgpu::ocl {

/// All functions. The loader of OpenCL finds it at the beginning of whatever a handle points to.
extern cl_icd_dispatch const Dispatch;

enum class Kind : std::uint32_t {
	Platform = 0x39500001,
	Device,
	Context,
	Queue,
	Buffer,
	Program,
	Kernel,
	Event,
};

/**
 * What all objects begin with. There are two counts: that of the program, which it can ask for, and that of all who
 * refer to it, for which the program counts once. So a buffer that was released stays until the last command has used
 * it.
 */
struct Object {
	explicit Object(Kind ofKind) noexcept
		: kind{ofKind} {}

	Object(Object const&)			  = delete;
	Object& operator= (Object const&) = delete;

	cl_icd_dispatch const*	   dispatch{&Dispatch};  //!< First: whoever made the loader has decided this
	Kind const				   kind;
	std::atomic<std::uint32_t> users{1};
	std::atomic<std::uint32_t> references{1};
};

/// A handle can be anything. This only finds the usual mistakes.
template <typename T>
bool
isValid(T const* object) noexcept {
	return object && object->kind == T::Type && object->users > 0;
}

/// Keeps an object.
template <typename T>
class Ref final {
public:
	Ref() noexcept = default;

	explicit Ref(T* object) noexcept
		: _object{object} {
		if (_object) {
			++_object->references;
		}
	}

	Ref(Ref const& other) noexcept
		: Ref{other._object} {}

	Ref(Ref&& other) noexcept
		: _object{std::exchange(other._object, nullptr)} {}

	~Ref() { drop(_object); }

	Ref& operator= (Ref other) noexcept {
		std::swap(_object, other._object);
		return *this;
	}

	/// Take the reference that a new object begins with.
	static Ref adopt(T* object) noexcept {
		auto result	   = Ref{};
		result._object = object;
		return result;
	}

	static void drop(T* object) noexcept {
		if (object && --object->references == 0) {
			destroy(object);
		}
	}

	T*	 get() const noexcept { return _object; }
	T*	 operator->() const noexcept { return _object; }
	T&	 operator* () const noexcept { return *_object; }
	bool isNone() const noexcept { return _object == nullptr; }

	/// The program gets it.
	T* release() noexcept { return std::exchange(_object, nullptr); }

private:
	T* _object{nullptr};
};

template <typename T>
cl_int
retain(T* object, cl_int invalid) noexcept {
	if (!isValid(object)) {
		return invalid;
	}
	++object->users;
	return CL_SUCCESS;
}

template <typename T>
cl_int
release(T* object, cl_int invalid) noexcept {
	if (!isValid(object)) {
		return invalid;
	}
	if (--object->users == 0) {
		Ref<T>::drop(object);
	}
	return CL_SUCCESS;
}


/**
 * A thread for a context: for what other threads must not do, as they would wait for themselves. Callbacks of the
 * program run here, and what belongs to the GPU is freed here. It ends with the context, and nobody waits for it.
 */
class Service final : public std::enable_shared_from_this<Service> {
public:
	static std::shared_ptr<Service> start();

	void post(std::function<void()> task);

	/// Wait until everything that was asked for is done. Not for a task of this.
	void drain();

	/// Only for a task of this, and the last one.
	void end() noexcept { _hasEnded = true; }

private:
	void run() noexcept;

	std::mutex						  _mutex{};
	std::condition_variable			  _hasNews{};
	std::deque<std::function<void()>> _tasks{};
	bool							  _isBusy{false};
	bool							  _hasEnded{false};  //!< Only for its thread
	std::thread::id					  _thread{};
};


/// A queue of the server, which several of the program can share: the server has only a few.
struct Lane {
	std::unique_ptr<RemoteQueue> queue{};
	std::mutex					 mutex{};  //!< For whoever submits
	std::atomic<bool>			 hasFailed{false};
	int							 users{0};  //!< For the context

	void submit(BatchBuilder& batch, RemoteQueue::Done done);
};


/// What a build has made. It is freed when no kernel and no command uses it.
struct Built {
	Ref<_cl_context>		context{};
	uint64					program{0};
	std::vector<KernelInfo> kernels{};

	~Built();
};


struct Command;

}  // End of namespace ninepgpu::ocl


struct _cl_platform_id : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Platform;

	_cl_platform_id() noexcept
		: Object{Type} {}
};

struct _cl_device_id : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Device;

	_cl_device_id(ninepgpu::RemoteGpu from, ninepgpu::Properties said);

	/// A number of "info", or something else if it is not there.
	cl_ulong	number(std::string_view name, cl_ulong otherwise = 0) const;
	std::string text(std::string_view name) const;
	bool		has(std::string_view name, std::string_view word) const;

	ninepgpu::RemoteGpu const  gpu;
	ninepgpu::Properties const info;

	cl_device_type		  deviceType{CL_DEVICE_TYPE_GPU};
	cl_ulong			  memoryBytes{0};
	cl_ulong			  largestBuffer{0};
	size_t				  largestGroup{1};
	std::array<size_t, 3> largestSides{1, 1, 1};
	size_t				  alignment{128};  //!< Of a part of a buffer, in bytes
	cl_ulong			  localBytes{0};
	size_t				  largestParameters{1024};
};

struct _cl_context : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Context;

	_cl_context(cl_device_id ofDevice, std::unique_ptr<ninepgpu::RemoteContext> made,
				std::vector<cl_context_properties> asked);

	/// A queue of the server that few others use.
	ninepgpu::Result<std::shared_ptr<ninepgpu::ocl::Lane>> takeLane();
	void												   giveBack(ninepgpu::ocl::Lane& lane) noexcept;

	/// The server can have no room because something is still to be freed.
	ninepgpu::Result<cl_ulong> allocate(cl_ulong bytes);

	cl_device_id const							  device;
	std::unique_ptr<ninepgpu::RemoteContext>	  remote;
	std::vector<cl_context_properties> const	  properties;
	std::shared_ptr<ninepgpu::ocl::Service> const service;

	/// From the clock of the GPU to that of this computer. The fastest news of an end says it best.
	std::atomic<std::int64_t> clockOffset{INT64_MAX};

	std::mutex										  lanesMutex{};
	std::vector<std::shared_ptr<ninepgpu::ocl::Lane>> lanes{};
};

struct _cl_event : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Event;
	using Callback			   = void(CL_CALLBACK*)(cl_event, cl_int, void*);  // NOLINT(readability/casting)

	_cl_event(cl_context ofContext, cl_command_queue ofQueue, cl_command_type ofCommand);

	/// @param newStatus Of CL_QUEUED to CL_COMPLETE, or an error. Nothing happens after the last one.
	void become(cl_int newStatus);

	/// Until it is done. @return CL_COMPLETE or an error
	cl_int wait();

	void onStatus(cl_int which, Callback callback, void* data);

	ninepgpu::ocl::Ref<_cl_context>		  context;
	ninepgpu::ocl::Ref<_cl_command_queue> queue;  //!< None for one of the program
	cl_command_type const				  command;

	// Of this computer's clock. They do not change any more when it is done
	std::atomic<cl_ulong> queued{0};
	std::atomic<cl_ulong> submitted{0};
	std::atomic<cl_ulong> started{0};
	std::atomic<cl_ulong> ended{0};

	std::atomic<cl_int> status;

private:
	struct Waiting {
		cl_int	 which;
		Callback callback;
		void*	 data;
	};
	void call(Waiting const& waiting, cl_int newStatus);

	std::mutex				_mutex{};
	std::condition_variable _isDone{};
	std::vector<Waiting>	_callbacks{};
};

struct _cl_mem : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Buffer;
	using Callback			   = void(CL_CALLBACK*)(cl_mem, void*);  // NOLINT(readability/casting)

	struct Mapping {
		void*						 pointer{nullptr};
		std::unique_ptr<std::byte[]> memory{};  //!< None if it is that of the program
		size_t						 offset{0};
		size_t						 bytes{0};
		bool						 isWritten{false};
	};

	_cl_mem(cl_context ofContext, cl_mem ofParent, cl_mem_flags withFlags, cl_ulong number, size_t at, size_t size,
			void* ofHost);

	ninepgpu::ocl::Ref<_cl_context> context;
	ninepgpu::ocl::Ref<_cl_mem>		parent;
	cl_mem_flags const				flags;
	cl_ulong const					buffer;  //!< For the server
	size_t const					offset;  //!< In it
	size_t const					bytes;
	void* const						host;

	std::mutex								mutex{};
	std::vector<Mapping>					mappings{};
	std::vector<std::pair<Callback, void*>> callbacks{};
};

struct _cl_program : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Program;

	/// What it was made by, or for.
	enum class Is : std::uint8_t {
		Source,
		Object,  //!< By clCompileProgram: only to be linked
		Library,  //!< The same, from several
		Linked,  //!< By clLinkProgram
	};

	_cl_program(cl_context ofContext, std::string ofFormat, std::string text, Is made = Is::Source);

	ninepgpu::ocl::Ref<_cl_context> context;
	std::string const				format;
	std::string const				source;

	std::mutex							  mutex{};
	Is									  is;
	std::string							  object{};  //!< The source with what it includes, and its options
	std::string							  objectOptions{};
	cl_build_status						  status{CL_BUILD_NONE};
	std::string							  options{};
	std::string							  log{};
	std::shared_ptr<ninepgpu::ocl::Built> built{};
	std::atomic<unsigned>				  kernels{0};  //!< While there are some, it can not be built again
};

struct _cl_kernel : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Kernel;

	struct Argument {
		enum class Is : std::uint8_t { None, Buffer, Scalar, Local };
		Is					   is{Is::None};
		cl_mem				   buffer{nullptr};  //!< The program has to keep it
		cl_ulong			   localBytes{0};
		std::vector<std::byte> value{};
	};

	_cl_kernel(cl_program ofProgram, std::shared_ptr<ninepgpu::ocl::Built> from, ninepgpu::KernelInfo const& about);
	~_cl_kernel();

	ninepgpu::ocl::Ref<_cl_program>				program;
	std::shared_ptr<ninepgpu::ocl::Built> const built;
	ninepgpu::KernelInfo const&					info;

	std::mutex			  mutex{};
	std::vector<Argument> arguments;
};

struct _cl_command_queue : ninepgpu::ocl::Object {
	static constexpr auto Type = ninepgpu::ocl::Kind::Queue;

	_cl_command_queue(cl_context ofContext, std::shared_ptr<ninepgpu::ocl::Lane> ofServer,
					  cl_command_queue_properties asked);
	~_cl_command_queue();

	void push(ninepgpu::ocl::Command&& command);

	/// What was given until now begins without waiting for more.
	void flush();

	void finish();

	bool isProfiled() const noexcept { return (properties & CL_QUEUE_PROFILING_ENABLE) != 0; }

	ninepgpu::ocl::Ref<_cl_context>			   context;
	cl_command_queue_properties const		   properties;
	std::shared_ptr<ninepgpu::ocl::Lane> const lane;

private:
	struct Gathered;

	void run();
	void send(Gathered& gathered);
	void add(Gathered& gathered, ninepgpu::ocl::Command&& command);
	void doDirectly(ninepgpu::ocl::Command& command);

	std::mutex						   _mutex{};
	std::condition_variable			   _hasNews{};
	std::deque<ninepgpu::ocl::Command> _commands{};
	size_t							   _unfinished{0};  //!< Commands that were given and are not done
	size_t							   _gathered{0};  //!< Of them, those that wait for others to be sent with
	size_t							   _sent{0};  //!< Batches that are not done
	bool							   _wantsFlush{false};
	bool							   _isOver{false};
	std::thread						   _thread{};
};


namespace ninepgpu::ocl {

/// What a queue has to do. Either it goes into a batch, or a function does it when everything before it is done.
struct Command {
	Ref<_cl_event>				event{};
	std::vector<Ref<_cl_event>> waits{};

	std::vector<gpud::BatchCommand>	   batched{};
	std::vector<Solace::byte>		   storage{};  //!< Views of the commands are of this
	std::function<int(RemoteContext&)> direct{};

	// What it uses
	std::vector<Ref<_cl_mem>> buffers{};
	std::shared_ptr<Built>	  built{};
};

// When nobody refers to them any more
void destroy(_cl_platform_id* object) noexcept;
void destroy(_cl_device_id* object) noexcept;
void destroy(_cl_context* object) noexcept;
void destroy(_cl_command_queue* object) noexcept;
void destroy(_cl_mem* object) noexcept;
void destroy(_cl_program* object) noexcept;
void destroy(_cl_kernel* object) noexcept;
void destroy(_cl_event* object) noexcept;

/// @return None if it is no buffer that the program still has. Kernels do not keep those that were given to them.
Ref<_cl_mem> findBuffer(cl_mem handle) noexcept;

/// The error of OpenCL that says most about an errno.
cl_int toClError(int error) noexcept;

/// What NINEPGPU_DEBUG=1 writes to stderr. OpenCL has no place for the reasons of most errors.
void explain(std::string const& text) noexcept;

/// Nanoseconds.
cl_ulong nowNs() noexcept;

}  // End of namespace ninepgpu::ocl
#endif  // NINEPGPU_OCL_OBJECTS_HPP
