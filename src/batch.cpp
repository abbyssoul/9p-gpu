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
#include "batch.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <type_traits>

using namespace Solace;
using namespace gpud;

static_assert(std::endian::native == std::endian::little, "All of a batch is little-endian, and is copied as it is");


namespace {

struct RecordHeader {
	uint16 opcode{0};
	uint16 flags{0};
	uint32 bytes{0};  //!< Of the whole record
};
static_assert(sizeof(RecordHeader) == 8);

// What follows the header of a record. Names of what has to be 0 begin with "zero"

struct BindRecord {
	uint64 program{0};
	uint32 nameSize{0};
	uint32 zero{0};
};

struct BufferRecord {
	uint32 index{0};
	uint32 zero{0};
	uint64 buffer{0};
	uint64 offset{0};
};

struct ScalarRecord {
	uint32 index{0};
	uint32 size{0};
};

struct LocalRecord {
	uint32 index{0};
	uint32 zero{0};
	uint64 bytes{0};
};

struct DispatchRecord {
	uint32				  dimensions{0};
	uint32				  hasLocal{0};
	std::array<uint64, 3> offset{};
	std::array<uint64, 3> global{};
	std::array<uint64, 3> local{};
};

struct CopyRecord {
	uint64 from{0};
	uint64 to{0};
	uint64 fromOffset{0};
	uint64 toOffset{0};
	uint64 bytes{0};
};

struct FillRecord {
	uint64				 buffer{0};
	uint64				 offset{0};
	uint64				 bytes{0};
	uint32				 patternSize{0};
	uint32				 zero{0};
	std::array<byte, 16> pattern{};
};

struct WriteRecord {
	uint64 buffer{0};
	uint64 offset{0};
	uint32 size{0};
	uint32 zero{0};
};

constexpr size_t
padded(size_t bytes) noexcept {
	return (bytes + 7) / 8 * 8;
}

auto
invalid(StringLiteral why) noexcept {
	return makeError(GenericError::INVAL, why);
}

bool
isZero(MemoryView bytes) noexcept {
	return std::ranges::all_of(bytes, [](byte value) noexcept { return value == 0; });
}

/// Takes a record apart.
class Payload final {
public:
	explicit Payload(MemoryView bytes) noexcept
		: _bytes{bytes} {}

	template <typename T>
	bool take(T& dest) noexcept {
		static_assert(std::is_trivially_copyable_v<T>);
		if (_bytes.size() < sizeof(T)) {
			return false;
		}
		std::memcpy(&dest, _bytes.dataAddress(), sizeof(T));
		_bytes = _bytes.slice(sizeof(T), _bytes.size());
		return true;
	}

	/// All that is left has to be this, and zeros up to the next multiple of 8.
	bool takeRest(size_t size, MemoryView& dest) noexcept {
		if (size > _bytes.size() || padded(size) != _bytes.size() || !isZero(_bytes.slice(size, _bytes.size()))) {
			return false;
		}
		dest   = _bytes.slice(0, size);
		_bytes = {};
		return true;
	}

	bool isEmpty() const noexcept { return _bytes.empty(); }

private:
	MemoryView _bytes;
};

using Parsed = BatchReader::Result<BatchCommand>;

Parsed
parseBind(Payload payload) noexcept {
	auto record = BindRecord{};
	auto name	= MemoryView{};
	if (!payload.take(record) || record.zero != 0 || record.nameSize == 0 ||
		record.nameSize > worker::KernelRun::MaxName || !payload.takeRest(record.nameSize, name)) {
		return invalid("bind: its size, or a field that has to be 0");
	}
	auto const text =
		StringView{reinterpret_cast<char const*>(name.dataAddress()), static_cast<StringView::size_type>(name.size())};
	if (text.contains('\0')) {
		return invalid("bind: the name has a zero in it");
	}

	return Ok(BatchCommand{command::BindProgram{record.program, text}});
}

Parsed
parseBuffer(Payload payload) noexcept {
	auto record = BufferRecord{};
	if (!payload.take(record) || record.zero != 0 || !payload.isEmpty() || record.index >= BatchReader::MaxArguments) {
		return invalid("argument: its size, its index, or a field that has to be 0");
	}

	return Ok(BatchCommand{command::SetBuffer{record.index, record.buffer, record.offset}});
}

Parsed
parseScalar(Payload payload) noexcept {
	auto record = ScalarRecord{};
	auto value	= MemoryView{};
	if (!payload.take(record) || record.size == 0 || record.size > BatchReader::MaxScalar ||
		!payload.takeRest(record.size, value) || record.index >= BatchReader::MaxArguments) {
		return invalid("argument: its size, its index, or a field that has to be 0");
	}

	return Ok(BatchCommand{command::SetScalar{record.index, value}});
}

Parsed
parseLocal(Payload payload) noexcept {
	auto record = LocalRecord{};
	if (!payload.take(record) || record.zero != 0 || !payload.isEmpty() || record.index >= BatchReader::MaxArguments ||
		record.bytes == 0) {
		return invalid("argument: its size, its index, or a field that has to be 0");
	}

	return Ok(BatchCommand{command::SetLocal{record.index, record.bytes}});
}

Parsed
parseDispatch(Payload payload) noexcept {
	auto record = DispatchRecord{};
	if (!payload.take(record) || !payload.isEmpty() || record.dimensions < 1 || record.dimensions > 3 ||
		record.hasLocal > 1) {
		return invalid("dispatch: its size, or its dimensions");
	}
	for (size_t i = 0; i < 3; ++i) {
		auto const isUsed = i < record.dimensions;
		if (isUsed ? record.global[i] == 0 || (record.hasLocal != 0 && record.local[i] == 0)
				   : record.global[i] != 0 || record.offset[i] != 0 || record.local[i] != 0) {
			return invalid("dispatch: a size is 0, or one that is not used is not");
		}
		if (record.hasLocal == 0 && record.local[i] != 0) {
			return invalid("dispatch: it has sizes of groups, and says that it has none");
		}
	}

	return Ok(BatchCommand{
		command::Dispatch{record.dimensions, record.hasLocal != 0, record.offset, record.global, record.local}});
}

Parsed
parseCopy(Payload payload) noexcept {
	auto record = CopyRecord{};
	if (!payload.take(record) || !payload.isEmpty() || record.bytes == 0) {
		return invalid("copy: its size");
	}

	return Ok(BatchCommand{command::Copy{record.from, record.to, record.fromOffset, record.toOffset, record.bytes}});
}

Parsed
parseFill(Payload payload, MemoryView bytes) noexcept {
	auto record = FillRecord{};
	if (!payload.take(record) || record.zero != 0 || !payload.isEmpty() || record.bytes == 0) {
		return invalid("fill: its size, or a field that has to be 0");
	}
	auto const size = record.patternSize;
	if (size == 0 || size > record.pattern.size() || !std::has_single_bit(size) || record.offset % size != 0 ||
		record.bytes % size != 0) {
		return invalid("fill: a pattern has 1, 2, 4, 8 or 16 bytes, and offset and size are multiples of that");
	}
	auto const pattern = bytes.slice(offsetof(FillRecord, pattern), sizeof(FillRecord));
	if (!isZero(pattern.slice(size, pattern.size()))) {
		return invalid("fill: a field that has to be 0");
	}

	return Ok(BatchCommand{command::Fill{record.buffer, record.offset, record.bytes, pattern.slice(0, size)}});
}

Parsed
parseWrite(Payload payload) noexcept {
	auto record = WriteRecord{};
	auto data	= MemoryView{};
	if (!payload.take(record) || record.zero != 0 || record.size == 0 || record.size > BatchReader::MaxWrite ||
		!payload.takeRest(record.size, data)) {
		return invalid("write: its size, or a field that has to be 0");
	}

	return Ok(BatchCommand{command::Write{record.buffer, record.offset, data}});
}

Parsed
parse(uint16 opcode, MemoryView bytes) noexcept {
	switch (static_cast<Opcode>(opcode)) {
	case Opcode::BindProgram: return parseBind(Payload{bytes});
	case Opcode::SetBuffer: return parseBuffer(Payload{bytes});
	case Opcode::SetScalar: return parseScalar(Payload{bytes});
	case Opcode::SetLocal: return parseLocal(Payload{bytes});
	case Opcode::Dispatch: return parseDispatch(Payload{bytes});
	case Opcode::Barrier:
		if (!bytes.empty()) {
			return invalid("barrier: its size");
		}
		return Ok(BatchCommand{command::Barrier{}});
	case Opcode::Copy: return parseCopy(Payload{bytes});
	case Opcode::Fill: return parseFill(Payload{bytes}, bytes);
	case Opcode::Write: return parseWrite(Payload{bytes});
	}

	return invalid("there is no such opcode");
}

/// Notes what commands need, and what can be wrong with them as a whole.
class NeedsCollector final {
public:
	bool operator() (command::BindProgram const& command) {
		_isBound = true;
		_programs.insert(command.program);
		return true;
	}
	bool operator() (command::SetBuffer const& command) { return needs(command.buffer, command.offset, 1); }
	bool operator() (command::SetScalar const&) const noexcept { return true; }
	bool operator() (command::SetLocal const&) const noexcept { return true; }
	bool operator() (command::Barrier const&) const noexcept { return true; }
	bool operator() (command::Dispatch const&) noexcept {
		++_needs.dispatchCount;
		_why = "dispatch: no program was bound before";
		return _isBound;
	}
	bool operator() (command::Copy const& command) {
		if (!needs(command.from, command.fromOffset, command.bytes) ||
			!needs(command.to, command.toOffset, command.bytes)) {
			return false;
		}
		_why = "copy: both parts are of one buffer, and overlap";
		return command.from != command.to || command.fromOffset >= command.toOffset + command.bytes ||
			   command.toOffset >= command.fromOffset + command.bytes;
	}
	bool operator() (command::Fill const& command) { return needs(command.buffer, command.offset, command.bytes); }
	bool operator() (command::Write const& command) {
		_needs.writtenBytes += command.data.size();
		return needs(command.buffer, command.offset, command.data.size());
	}

	StringLiteral why() const noexcept { return _why; }

	BatchNeeds take() && {
		_needs.buffers.reserve(_ends.size());
		for (auto const& [buffer, end] : _ends) {
			_needs.buffers.push_back({buffer, end});
		}
		_needs.programs.assign(_programs.begin(), _programs.end());

		return mv(_needs);
	}

private:
	bool needs(uint64 buffer, uint64 offset, uint64 bytes) {
		_why = "offset and size are too large";
		if (bytes > std::numeric_limits<uint64>::max() - offset) {
			return false;
		}
		auto& end = _ends[buffer];
		end		  = std::max(end, offset + bytes);
		return true;
	}

	BatchNeeds				 _needs{};
	std::map<uint64, uint64> _ends{};  //!< By buffer: so many bytes it has to have
	std::set<uint64>		 _programs{};
	StringLiteral			 _why{"batch"};
	bool					 _isBound{false};
};


/// Appends records to a batch.
class RecordWriter final {
public:
	explicit RecordWriter(std::vector<byte>& bytes) noexcept
		: _bytes{bytes} {}

	template <typename Record>
	void add(Opcode opcode, Record const& record, MemoryView rest = {}) {
		begin(opcode, sizeof(record) + rest.size());
		append(wrapMemory(reinterpret_cast<byte const*>(&record), sizeof(record)));
		append(rest);
		_bytes.resize(padded(_bytes.size()));
	}

	void begin(Opcode opcode, size_t size) {
		auto const header =
			RecordHeader{static_cast<uint16>(opcode), 0, static_cast<uint32>(sizeof(RecordHeader) + padded(size))};
		append(wrapMemory(reinterpret_cast<byte const*>(&header), sizeof(header)));
	}

	void operator() (command::BindProgram const& command) {
		add(Opcode::BindProgram, BindRecord{command.program, command.kernel.size()}, command.kernel.view());
	}
	void operator() (command::SetBuffer const& command) {
		add(Opcode::SetBuffer, BufferRecord{command.index, 0, command.buffer, command.offset});
	}
	void operator() (command::SetScalar const& command) {
		add(Opcode::SetScalar, ScalarRecord{command.index, static_cast<uint32>(command.value.size())}, command.value);
	}
	void operator() (command::SetLocal const& command) {
		add(Opcode::SetLocal, LocalRecord{command.index, 0, command.bytes});
	}
	void operator() (command::Dispatch const& command) {
		add(Opcode::Dispatch, DispatchRecord{command.dimensions, command.hasLocal ? 1U : 0U, command.offset,
											 command.global, command.local});
	}
	void operator() (command::Barrier const&) { begin(Opcode::Barrier, 0); }
	void operator() (command::Copy const& command) {
		add(Opcode::Copy, CopyRecord{command.from, command.to, command.fromOffset, command.toOffset, command.bytes});
	}
	void operator() (command::Fill const& command) {
		auto record =
			FillRecord{command.buffer, command.offset, command.bytes, static_cast<uint32>(command.pattern.size())};
		std::memcpy(record.pattern.data(), command.pattern.dataAddress(),
					std::min(record.pattern.size(), size_t{command.pattern.size()}));
		add(Opcode::Fill, record);
	}
	void operator() (command::Write const& command) {
		add(Opcode::Write, WriteRecord{command.buffer, command.offset, static_cast<uint32>(command.data.size())},
			command.data);
	}

private:
	void append(MemoryView bytes) { _bytes.insert(_bytes.end(), bytes.begin(), bytes.end()); }

	std::vector<byte>& _bytes;
};

}  // anonymous namespace


BatchReader::Result<BatchReader>
BatchReader::open(MemoryView bytes) noexcept {
	auto header = BatchHeader{};
	if (bytes.size() < sizeof(header) || bytes.size() > MaxBytes) {
		return invalid("batch: its size");
	}
	std::memcpy(&header, bytes.dataAddress(), sizeof(header));
	if (header.magic != BatchHeader::Magic || header.version != BatchHeader::Version) {
		return invalid("batch: it does not begin with 9PGQ and version 1");
	}
	if (header.totalBytes != bytes.size()) {
		return invalid("batch: it says that it has another size. A mount divides what is larger than its msize");
	}
	if ((header.flags & ~BatchHeader::Profile) != 0 || header.number == 0) {
		return invalid("batch: unknown flags, or the number 0");
	}
	if (header.commandCount == 0 || header.commandCount > MaxCommands) {
		return invalid("batch: it can have from 1 to 16384 commands");
	}

	return Ok(BatchReader{header, bytes.slice(sizeof(header), bytes.size())});
}


uint64
BatchReader::numberOf(MemoryView bytes) noexcept {
	auto header = BatchHeader{};
	if (bytes.size() < sizeof(header)) {
		return 0;
	}
	std::memcpy(&header, bytes.dataAddress(), sizeof(header));

	return header.magic == BatchHeader::Magic && header.version == BatchHeader::Version ? header.number : 0;
}


BatchReader::Result<Optional<BatchCommand>>
BatchReader::next() noexcept {
	if (_count == _header.commandCount) {
		if (!_rest.empty()) {
			return invalid("batch: something follows its last command");
		}
		return Ok(Optional<BatchCommand>{});
	}

	auto header = RecordHeader{};
	if (_rest.size() < sizeof(header)) {
		return invalid("batch: it has fewer commands than it says");
	}
	std::memcpy(&header, _rest.dataAddress(), sizeof(header));
	if (header.flags != 0 || header.bytes < sizeof(header) || header.bytes % 8 != 0 || header.bytes > _rest.size()) {
		return invalid("batch: size or flags of a command");
	}

	auto command = parse(header.opcode, _rest.slice(sizeof(header), header.bytes));
	if (!command) {
		return command.moveError();
	}
	_rest = _rest.slice(header.bytes, _rest.size());
	++_count;

	return Ok(Optional<BatchCommand>{command.moveResult()});
}


Solace::Result<BatchNeeds, Error>
BatchNeeds::of(MemoryView bytes) {
	auto reader = BatchReader::open(bytes);
	if (!reader) {
		return reader.moveError();
	}

	auto collector = NeedsCollector{};
	while (true) {
		auto command = (*reader).next();
		if (!command) {
			return command.moveError();
		}
		if (!*command) {
			break;
		}
		if (!std::visit(collector, **command)) {
			return invalid(collector.why());
		}
	}

	auto needs		   = mv(collector).take();
	needs.commandCount = (*reader).header().commandCount;

	return Ok(mv(needs));
}


BatchBuilder::BatchBuilder(uint64 number, uint16 flags)
	: _header{.flags = flags, .number = number}
	, _bytes(sizeof(BatchHeader)) {}


BatchBuilder&
BatchBuilder::add(BatchCommand const& command) {
	std::visit(RecordWriter{_bytes}, command);
	++_header.commandCount;

	return *this;
}


BatchBuilder&
BatchBuilder::add(worker::KernelRun const& kernel) {
	using Kind = worker::KernelArgument::Kind;
	add(command::BindProgram{kernel.program, StringView{kernel.name.data(), static_cast<uint16>(kernel.nameSize)}});
	for (uint32 i = 0; i < kernel.argumentCount; ++i) {
		auto const& argument = kernel.arguments[i];
		switch (argument.kind) {
		case Kind::Buffer: add(command::SetBuffer{i, argument.value, argument.offset}); break;
		case Kind::Value:
			add(command::SetScalar{i, wrapMemory(reinterpret_cast<byte const*>(&argument.value), argument.size)});
			break;
		case Kind::Local: add(command::SetLocal{i, argument.value}); break;
		}
	}

	return add(command::Dispatch{kernel.dimensions, kernel.hasLocal != 0, kernel.offset, kernel.global, kernel.local});
}


MemoryView
BatchBuilder::bytes() noexcept {
	_header.totalBytes = static_cast<uint32>(_bytes.size());
	std::memcpy(_bytes.data(), &_header, sizeof(_header));

	return wrapMemory(static_cast<byte const*>(_bytes.data()), _bytes.size());
}
