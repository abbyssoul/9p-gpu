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
#include "gpu.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <span>
#include <sstream>
#include <utility>

#include <fcntl.h>

using namespace Solace;
using namespace ninepgpu;


namespace {

/// More than the server works on at once, so that it never has to wait for the next one.
constexpr auto PartsAtOnce = 16;

/// A source can be written in parts of this size.
constexpr auto FileMode = O_RDWR;

/// Numbers of errors that replies of "ctl" name.
int
errorNamed(std::string_view name) noexcept {
	constexpr std::pair<std::string_view, int> Names[] = {
		{"ENOMEM", ENOMEM}, {"ENOSPC", ENOSPC}, {"EINVAL", EINVAL},		  {"ENOENT", ENOENT},		  {"EBUSY", EBUSY},
		{"EAGAIN", EAGAIN}, {"EFBIG", EFBIG},	{"ECANCELED", ECANCELED}, {"EOPNOTSUPP", EOPNOTSUPP},
	};
	auto const found = std::ranges::find(Names, name, &std::pair<std::string_view, int>::first);
	return found != std::end(Names) ? found->second : EIO;
}

ninepgpu::Result<uint64>
parseNumber(std::string_view text) noexcept {
	auto number			  = uint64{0};
	auto const [end, bad] = std::from_chars(text.data(), text.data() + text.size(), number);
	if (bad != std::errc{} || end != text.data() + text.size()) {
		return makeSystemError(EPROTO, "a reply is no number");
	}
	return Ok(uint64{number});
}

MemoryView
viewOf(std::string_view text) noexcept {
	return wrapMemory(reinterpret_cast<byte const*>(text.data()), text.size());
}

template <typename F>
void
forEachLine(std::string_view text, F&& f) {
	while (!text.empty()) {
		auto const end = std::min(text.find('\n'), text.size());
		f(text.substr(0, end));
		text.remove_prefix(std::min(end + 1, text.size()));
	}
}


/// Counts what is under way of something that has many parts.
class Parts final {
public:
	/// Wait until another one may begin. @return False if one has failed.
	bool begin() {
		auto lock = std::unique_lock{_mutex};
		_isLess.wait(lock, [this]() noexcept { return _count < PartsAtOnce; });
		_count += _error == 0;
		return _error == 0;
	}

	void end(int error) {
		auto const lock = std::lock_guard{_mutex};
		_error			= _error != 0 ? _error : error;
		--_count;
		_isLess.notify_one();  // With the mutex, as this can be destroyed after it
	}

	/// Wait for all. @return 0, or the first error.
	int finish() {
		auto lock = std::unique_lock{_mutex};
		_isLess.wait(lock, [this]() noexcept { return _count == 0; });
		return _error;
	}

private:
	std::mutex				_mutex{};
	std::condition_variable _isLess{};
	int						_count{0};
	int						_error{0};
};


/// @param isLine It ends with the first line, so nobody has to ask whether there is more.
std::string
readAll(Connection& connection, Connection::Fid fid, bool isLine = false) {
	auto text = std::string{};
	auto part = std::vector<char>(64 * 1024);
	while (true) {
		auto count	= size_t{0};
		auto waiter = Waiter{};
		auto tell	= waiter.done();
		connection.read(fid, text.size(), wrapMemory(part.data(), std::min<size_t>(part.size(), connection.maxData())),
						[&](int error, MemoryView answer) {
							count = answer.size();
							tell(error, {});
						});
		if (waiter.wait() != 0 || count == 0) {
			return text;
		}
		text.append(part.data(), count);
		if (isLine && text.back() == '\n') {
			return text;
		}
	}
}

}  // anonymous namespace


/////////////////////////////////////////////////////////////
/// Text
/////////////////////////////////////////////////////////////

Properties
ninepgpu::parseProperties(std::string_view text) {
	auto result = Properties{};
	forEachLine(text, [&](std::string_view line) {
		if (auto const colon = line.find(": "); colon != std::string_view::npos) {
			result.emplace(line.substr(0, colon), line.substr(colon + 2));
		}
	});

	return result;
}


std::vector<KernelInfo>
ninepgpu::parseKernels(std::string_view text) {
	auto result = std::vector<KernelInfo>{};
	forEachLine(text, [&](std::string_view line) {
		auto words = std::istringstream{std::string{line}};
		auto what  = std::string{};
		words >> what;
		if (what == "kernel:") {
			auto kernel = KernelInfo{};
			words >> kernel.name >> kernel.workGroupSize >> kernel.preferredMultiple >> kernel.localBytes >>
				kernel.privateBytes >> kernel.requiredSize[0] >> kernel.requiredSize[1] >> kernel.requiredSize[2];
			if (words) {
				result.push_back(mv(kernel));
			}
		} else if (what == "argument:" && !result.empty()) {
			auto argument = KernelInfo::Argument{};
			words >> argument.addressSpace >> argument.access >> argument.qualifiers >> argument.name >> std::ws;
			std::getline(words, argument.type);
			result.back().arguments.push_back(mv(argument));
		}
	});

	return result;
}


ninepgpu::Result<Properties>
ninepgpu::readInfo(Address const& address, std::string const& share) {
	auto connection = Connection::open(address, share);
	if (!connection) {
		return connection.moveError();
	}
	auto const fid = (*connection)->makeFid();
	if (auto const error = (*connection)->openAndWait(fid, {"info"}, O_RDONLY); error != 0) {
		return makeSystemError(error, "info");
	}

	return Ok(parseProperties(readAll(**connection, fid)));
}


/////////////////////////////////////////////////////////////
/// Contexts
/////////////////////////////////////////////////////////////

ninepgpu::Result<std::unique_ptr<RemoteContext>>
RemoteContext::make(Address const& address, std::string const& share) {
	auto opened = Connection::open(address, share);
	if (!opened) {
		return opened.moveError();
	}
	auto	   connection = opened.moveResult();
	auto const clone	  = connection->makeFid();
	if (auto const error = connection->openAndWait(clone, {"clone"}, O_RDONLY); error != 0) {
		return makeSystemError(error, "clone");
	}
	auto number = readAll(*connection, clone, true);  // It waits until the context is ready
	if (number.empty()) {
		return makeSystemError(EIO, "the context could not be started");
	}
	number.pop_back();

	auto made  = std::make_unique<RemoteContext>(mv(connection), mv(number));
	made->_ctl = made->_connection->makeFid();
	if (auto const error = made->_connection->openAndWait(made->_ctl, {"ctx", made->_number, "ctl"}, O_RDWR);
		error != 0) {
		return makeSystemError(error, "ctl");
	}

	return Ok(mv(made));
}


std::string
RemoteContext::readText(std::initializer_list<std::string_view> names) {
	auto const fid	= _connection->makeFid();
	auto	   text = std::string{};
	if (_connection->openAndWait(fid, names, O_RDONLY) == 0) {
		text = readAll(*_connection, fid);
	}
	_connection->clunk(fid);

	return text;
}


ninepgpu::Result<std::string>
RemoteContext::commandAt(Connection::Fid fid, std::string const& text) {
	auto written = Waiter{};
	_connection->write(fid, 0, viewOf(text), written.done());
	if (auto const error = written.wait(); error != 0) {
		return makeSystemError(error, "ctl");
	}
	auto reply = readAll(*_connection, fid, true);
	if (reply.starts_with("ok")) {
		reply.erase(0, 2);
		std::erase_if(reply, [](char c) noexcept { return c == ' ' || c == '\n'; });
		return Ok(mv(reply));
	}
	auto words = std::istringstream{reply};
	auto name  = std::string{};
	words >> name >> name;

	return makeSystemError(errorNamed(name), "ctl");
}


ninepgpu::Result<std::string>
RemoteContext::command(std::string const& text, std::string const& queue) {
	auto const lock = std::lock_guard{_commandMutex};
	if (queue.empty()) {
		return commandAt(_ctl, text);
	}
	auto const [found, isNew] = _queueCtls.try_emplace(queue, Connection::Root);
	if (isNew) {
		found->second	 = _connection->makeFid();
		auto const error = _connection->openAndWait(found->second, {"ctx", _number, "queue", queue, "ctl"}, O_RDWR);
		if (error != 0) {
			_queueCtls.erase(found);
			return makeSystemError(error, "queue");
		}
	}

	return commandAt(found->second, text);
}


ninepgpu::Result<uint64>
RemoteContext::allocate(uint64 bytes, std::string_view access) {
	return command("alloc " + std::to_string(bytes) + ' ' + std::string{access} + '\n').then([](std::string&& reply) {
		return parseNumber(reply);
	});
}


int
RemoteContext::free(uint64 buffer) {
	{
		auto const lock = std::lock_guard{_filesMutex};
		if (auto const found = _buffers.find(buffer); found != _buffers.end()) {
			_connection->clunk(found->second);
			_buffers.erase(found);
		}
	}
	auto const freed = command("free " + std::to_string(buffer) + '\n');

	return freed ? 0 : freed.getError().value();
}


/// It stays open, as buffers are mostly used more than once.
RemoteContext::OpenFile
RemoteContext::fileOf(uint64 buffer) {
	auto const lock			  = std::lock_guard{_filesMutex};
	auto const [found, isNew] = _buffers.try_emplace(buffer, Connection::Root);
	if (isNew) {
		auto const fid	 = _connection->makeFid();
		auto const error = _connection->openAndWait(fid, {"ctx", _number, "mem", std::to_string(buffer)}, O_RDWR);
		if (error != 0) {
			_buffers.erase(found);
			return {fid, error};
		}
		found->second = fid;
	}

	return {found->second, 0};
}


template <typename F>
int
RemoteContext::transfer(uint64 size, F&& begin) {
	auto parts = Parts{};
	for (auto at = uint64{0}; at < size && parts.begin();) {
		auto const count = std::min<uint64>(size - at, _connection->maxData());
		begin(at, count, parts);
		at += count;
	}

	return parts.finish();
}


int
RemoteContext::write(uint64 buffer, uint64 offset, MemoryView data) {
	auto const file = fileOf(buffer);
	if (file.error != 0) {
		return file.error;
	}

	return transfer(data.size(), [&](uint64 at, uint64 count, Parts& parts) {
		_connection->write(file.fid, offset + at, data.slice(at, at + count),
						   [&parts, count](int error, MemoryView answer) {
							   auto written = uint32{0};
							   if (error == 0 && answer.size() == sizeof(written)) {
								   std::memcpy(&written, answer.begin(), sizeof(written));
							   }
							   parts.end(error != 0 ? error : written != count ? EIO : 0);
						   });
	});
}


int
RemoteContext::read(uint64 buffer, uint64 offset, MutableMemoryView dest) {
	auto const file = fileOf(buffer);
	if (file.error != 0) {
		return file.error;
	}

	return transfer(dest.size(), [&](uint64 at, uint64 count, Parts& parts) {
		auto const part = wrapMemory(static_cast<byte*>(dest.dataAddress()) + at, count);
		_connection->read(file.fid, offset + at, part, [&parts, count](int error, MemoryView answer) {
			parts.end(error != 0 ? error : answer.size() != count ? EIO : 0);
		});
	});
}


/////////////////////////////////////////////////////////////
/// Programs
/////////////////////////////////////////////////////////////

ninepgpu::Result<uint64>
RemoteContext::makeProgram() {
	return command("prog\n").then([](std::string&& reply) { return parseNumber(reply); });
}


int
RemoteContext::freeProgram(uint64 program) {
	auto const freed = command("free-prog " + std::to_string(program) + '\n');
	return freed ? 0 : freed.getError().value();
}


Build
RemoteContext::build(uint64 program, std::string_view format, std::string_view source, std::string const& options) {
	auto const id	  = std::to_string(program);
	auto	   result = Build{};
	auto	   fid	  = _connection->makeFid();
	result.error	  = _connection->openAndWait(fid, {"ctx", _number, "prog", id, "source"}, FileMode | O_TRUNC);
	if (result.error == 0) {
		result.error = transfer(source.size(), [&](uint64 at, uint64 count, Parts& parts) {
			_connection->write(fid, at, viewOf(source.substr(at, count)),
							   [&parts](int error, MemoryView) { parts.end(error); });
		});
	}
	_connection->clunk(fid);
	if (result.error != 0) {
		return result;
	}

	fid			 = _connection->makeFid();
	result.error = _connection->openAndWait(fid, {"ctx", _number, "prog", id, "build"}, O_RDWR);
	if (result.error == 0) {
		auto const line	 = "format=" + std::string{format} + (options.empty() ? "" : " options=" + options) + '\n';
		auto const built = commandAt(fid, line);
		result.error	 = built ? 0 : built.getError().value();
	}
	_connection->clunk(fid);
	if (result.error == 0 || result.error == EINVAL) {
		result.log = readText({"ctx", _number, "prog", id, "log"});
	}
	if (result.error == 0) {
		result.kernels = parseKernels(readText({"ctx", _number, "prog", id, "kernels"}));
	}

	return result;
}


/////////////////////////////////////////////////////////////
/// Queues
/////////////////////////////////////////////////////////////

ninepgpu::Result<std::unique_ptr<RemoteQueue>>
RemoteContext::makeQueue(bool isOutOfOrder) {
	auto id = std::string{"0"};
	{
		auto const lock = std::lock_guard{_commandMutex};
		if (isOutOfOrder || std::exchange(_hasFirstQueue, true)) {
			id.clear();
		}
	}
	if (id.empty()) {
		auto made = command(isOutOfOrder ? "queue out-of-order\n" : "queue\n");
		if (!made) {
			return made.moveError();
		}
		id = made.moveResult();
	}

	return RemoteQueue::make(*this, mv(id));
}


ninepgpu::Result<std::unique_ptr<RemoteQueue>>
RemoteQueue::make(RemoteContext& context, std::string id) {
	auto&	   connection = context.connection();
	auto const submit	  = connection.makeFid();
	auto const events	  = connection.makeFid();
	auto	   error	  = connection.openAndWait(submit, {"ctx", context.number(), "queue", id, "submit"}, O_WRONLY);
	if (error == 0) {
		error = connection.openAndWait(events, {"ctx", context.number(), "queue", id, "events"}, O_RDONLY);
	}
	if (error != 0) {
		return makeSystemError(error, "queue");
	}

	return Ok(std::make_unique<RemoteQueue>(context, mv(id), submit, events));
}


RemoteQueue::RemoteQueue(RemoteContext& context, std::string id, Connection::Fid submit, Connection::Fid events)
	: _context{context}
	, _id{mv(id)}
	, _submit{submit}
	, _events{events}
	, _learner{[this]() noexcept { learn(); }} {}


RemoteQueue::~RemoteQueue() {
	auto& connection = _context.connection();
	connection.clunk(_submit);
	connection.clunk(_events);  // This ends the read that waits for news
	_learner.join();
	if (_id != "0") {
		_context.command("free-queue " + _id + '\n');  // It fails if something is not done. Then it stays
	}
}


/// Not with a Tfsync for each: one behind a batch fails if the next but one overtakes the next, as that one is missing.
void
RemoteQueue::submit(BatchBuilder& batch, Done done) {
	auto number = uint64{0};
	{
		auto lock = std::unique_lock{_mutex};
		_isLess.wait(lock, [this]() noexcept { return _pending.size() < MaxPending; });
		number = ++_last;
		_pending.emplace(number, Pending{.done = mv(done)});
		if (_isOver) {
			lock.unlock();
			finish(number, EIO);
			return;
		}
	}
	batch.setNumber(number);
	_context.connection().write(_submit, 0, batch.bytes(), [this, number](int error, MemoryView) {
		if (error != 0) {
			finish(number, error);
		}
	});
}


/// Wait for events, one read after the other.
void
RemoteQueue::learn() noexcept {
	auto events = std::vector<Event>(1024);
	while (true) {
		auto count	= size_t{0};
		auto waiter = Waiter{};
		auto tell	= waiter.done();
		_context.connection().read(_events, 0,
								   wrapMemory(reinterpret_cast<byte*>(events.data()), events.size() * sizeof(Event)),
								   [&](int error, MemoryView answer) {
									   count = answer.size() / sizeof(Event);
									   tell(error, {});
								   });
		auto const error = waiter.wait();
		if (error == ECANCELED) {  // Somebody else has ended all waits
			continue;
		}
		if (error != 0 || count == 0) {
			break;
		}
		for (auto const& event : std::span{events}.first(count)) {
			if (event.status == EOVERFLOW) {  // All until this one are done, and nobody knows how
				for (auto number = uint64{1}; number <= event.batch; ++number) {
					finish(number, EIO);
				}
				continue;
			}
			{
				auto const lock	 = std::lock_guard{_mutex};
				auto const found = _pending.find(event.batch);
				if (found != _pending.end()) {
					found->second.times.push_back(event);
				}
			}
			if (event.command == Event::WholeBatch) {
				finish(event.batch, static_cast<int>(event.status));
			}
		}
	}

	auto last = uint64{0};
	{
		auto const lock = std::lock_guard{_mutex};
		_isOver			= true;
		last			= _last;
	}
	for (auto number = last > MaxPending ? last - MaxPending : 1; number <= last; ++number) {
		finish(number, EIO);
	}
}


void
RemoteQueue::finish(uint64 number, int error) {
	{
		auto const lock	 = std::lock_guard{_mutex};
		auto const found = _pending.find(number);
		if (found == _pending.end() || found->second.isOver) {
			return;
		}
		found->second.isOver = true;
		found->second.error	 = error;
		_error				 = _error != 0 ? _error : error;
	}
	tell();
}


/// Whoever finishes the first one tells of it, and of those behind it that are done already.
void
RemoteQueue::tell() {
	auto lock = std::unique_lock{_mutex};
	if (_isTelling) {
		return;
	}
	_isTelling = true;
	while (!_pending.empty() && _pending.begin()->second.isOver) {
		auto const& first = _pending.begin()->second;  // Only this thread removes it
		lock.unlock();
		first.done(first.error, first.times);
		lock.lock();
		_pending.erase(_pending.begin());
		_isLess.notify_all();
	}
	_isTelling = false;
}


int
RemoteQueue::finish() {
	auto lock = std::unique_lock{_mutex};
	_isLess.wait(lock, [this]() noexcept { return _pending.empty() && !_isTelling; });

	return _error;
}


int
RemoteQueue::reset() {
	auto next = _context.command("reset\n", _id).then([](std::string&& reply) { return parseNumber(reply); });
	if (!next) {
		return next.getError().value();
	}
	auto const lock = std::lock_guard{_mutex};
	_last			= *next - 1;
	_error			= 0;

	return 0;
}
