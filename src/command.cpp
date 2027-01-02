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
#include "command.hpp"

#include <solace/posixErrorDomain.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <utility>

using namespace Solace;
using namespace gpud;


namespace {

constexpr bool
isBlank(char c) noexcept {
	return c == ' ' || c == '\t';
}

/// Takes one word after another from a line.
class Words final {
public:
	explicit Words(StringView line) noexcept
		: _rest{line} {}

	/// @return Empty if there are no more.
	StringView next() noexcept {
		auto const* const begin = std::ranges::find_if_not(_rest, isBlank);
		auto const* const end	= std::ranges::find_if(begin, _rest.end(), isBlank);
		auto const		  word	= StringView{begin, static_cast<StringView::size_type>(end - begin)};
		_rest					= StringView{end, static_cast<StringView::size_type>(_rest.end() - end)};

		return word;
	}

private:
	StringView _rest;
};


/// The whole word, or none. For a number without a sign, std::from_chars takes only digits: no '+', '-' or blanks.
template <typename T>
Optional<T>
parseNumber(StringView word) noexcept {
	auto			  number = T{0};
	auto const* const end	 = word.data() + word.size();
	auto const [ptr, error]	 = std::from_chars(word.data(), end, number);
	if (error != std::errc{} || ptr != end) {
		return none;
	}

	return number;
}

Optional<BufferAccess>
parseAccess(StringView word) noexcept {
	if (word.empty() || word.equals("rw")) {
		return BufferAccess::ReadWrite;
	}
	if (word.equals("ro")) {
		return BufferAccess::ReadOnly;
	}
	if (word.equals("wo")) {
		return BufferAccess::WriteOnly;
	}

	return none;
}

auto
refuse(StringLiteral reason) noexcept {
	return makeError(GenericError::INVAL, reason);
}

/// @return The command without its newline, or why it can not be one.
gpud::Result<StringView>
takeLine(StringView text, size_t maxSize) noexcept {
	if (text.size() > maxSize) {
		return refuse("the command is too long");
	}
	auto const line = text.endsWith('\n') ? text.substring(0, text.size() - 1) : text;
	if (line.contains('\n')) {
		return refuse("only one command can be written at once");
	}

	return Ok(StringView{line});
}


/// A value is in the first bytes, as a kernel gets it.
template <typename T>
Optional<KernelArgument>
parseValue(StringView word) noexcept {
	auto const value = parseNumber<T>(word);
	if (!value) {
		return none;
	}

	auto argument = KernelArgument{.kind = KernelArgument::Kind::Value, .size = sizeof(T)};
	std::memcpy(&argument.value, &*value, sizeof(T));

	return argument;
}

Optional<KernelArgument>
parseObject(KernelArgument::Kind kind, StringView word) noexcept {
	auto const number = parseNumber<uint64>(word);
	if (!number) {
		return none;
	}

	return KernelArgument{.kind = kind, .value = *number};
}

/// An argument of a kernel, such as "buf:1".
Optional<KernelArgument>
parseArgument(StringView word) noexcept {
	auto const colon = word.indexOf(':');
	if (!colon) {
		return none;
	}

	auto const type	 = word.substring(0, *colon);
	auto const value = word.substring(*colon + 1);
	if (type.equals("buf")) {
		return parseObject(KernelArgument::Kind::Buffer, value);
	}
	if (type.equals("local")) {
		return parseObject(KernelArgument::Kind::Local, value);
	}
	if (type.equals("u32")) {
		return parseValue<uint32>(value);
	}
	if (type.equals("u64")) {
		return parseValue<uint64>(value);
	}
	if (type.equals("f32")) {
		return parseValue<float>(value);
	}
	if (type.equals("f64")) {
		return parseValue<double>(value);
	}

	return none;
}


/// OpenCL takes a name as text that ends with a zero, so it would only see a part of some names.
constexpr bool
canBeInName(char c) noexcept {
	return static_cast<unsigned char>(c) > ' ' && c != '\x7F';
}


/// Reads what comes after "dispatch".
class DispatchParser final {
public:
	explicit DispatchParser(Words words) noexcept
		: _words{words}
		, _word{_words.next()} {}

	gpud::Result<KernelRun> parse() noexcept {
		auto const program = parseNumber<uint64>(take());
		auto const name	   = take();
		if (!program || name.empty()) {
			return refuse(Usage);
		}
		if (name.size() > KernelRun::MaxName || !std::ranges::all_of(name, canBeInName)) {
			return refuse("this can not be the name of a kernel");
		}

		auto run	 = KernelRun{};
		run.program	 = *program;
		run.nameSize = static_cast<uint32>(name.size());
		std::ranges::copy(name, run.name.begin());

		run.dimensions = 0;
		while (isNumberNext()) {
			auto const size = parseNumber<uint64>(take());
			if (!size || run.dimensions == run.global.size()) {
				return refuse(WrongSizes);
			}
			run.global[run.dimensions++] = *size;
		}
		if (run.dimensions == 0) {
			return refuse(WrongSizes);
		}

		auto const dimensions = run.dimensions;
		if (takeOption("--offset") && !readNumbers(dimensions, run.offset)) {
			return refuse("--offset needs as many numbers as there are sizes");
		}
		if (takeOption("--local")) {
			run.hasLocal = 1;
			if (!readNumbers(dimensions, run.local)) {
				return refuse("--local needs as many numbers as there are sizes");
			}
		}
		if (takeOption("--args")) {
			for (; !_word.empty(); ++run.argumentCount) {
				if (run.argumentCount == KernelRun::MaxArguments) {
					return refuse("a kernel can have 128 arguments at most");
				}
				auto const argument = parseArgument(take());
				if (!argument) {
					return refuse(
						"an argument has to be buf:, local:, u32:, u64:, f32: or f64:, and a number of that type");
				}
				run.arguments[run.argumentCount] = *argument;
			}
		}
		if (!_word.empty()) {
			return refuse(Usage);
		}

		return Ok(mv(run));
	}

private:
	static_assert(KernelRun::MaxArguments == 128, "A message above has this number");

	static constexpr StringLiteral WrongSizes{"there have to be one to three sizes, and all have to be numbers"};
	static constexpr StringLiteral Usage{"it has to be: dispatch <pid> <kernel> <gx> [<gy> [<gz>]] [--offset <ox> ...] "
										 "[--local <lx> ...] [--args <spec> ...]"};

	bool isNumberNext() const noexcept { return !_word.empty() && !_word.startsWith("--"); }

	StringView take() noexcept { return std::exchange(_word, _words.next()); }

	bool takeOption(StringView name) noexcept {
		if (!_word.equals(name)) {
			return false;
		}
		take();

		return true;
	}

	/// As many as there are dimensions. One more is noticed, as it is no option.
	template <size_t N>
	bool readNumbers(uint32 count, std::array<uint64, N>& dest) noexcept {
		for (uint32 i = 0; i < count; ++i) {
			auto const number = parseNumber<uint64>(take());
			if (!number) {
				return false;
			}
			dest[i] = *number;
		}

		return !isNumberNext();
	}

	Words	   _words;
	StringView _word;  //!< The next one, or empty at the end
};

}  // anonymous namespace


gpud::Result<Command>
gpud::parseCommand(StringView text) noexcept {
	auto line = takeLine(text, Command::MaxSize);
	if (!line) {
		return line.moveError();
	}

	auto	   words = Words{*line};
	auto const name	 = words.next();
	if (name.empty()) {
		return refuse("there is no command");
	}
	if (name.equals("alloc")) {
		auto const bytes  = parseNumber<uint64>(words.next());
		auto const access = parseAccess(words.next());
		if (!bytes || !access || !words.next().empty()) {
			return refuse("it has to be: alloc <bytes> [rw|ro|wo]");
		}
		return Ok(Command{.kind = Command::Kind::Allocate, .number = *bytes, .access = *access});
	}
	if (name.equals("free")) {
		auto const buffer = parseNumber<uint64>(words.next());
		if (!buffer || !words.next().empty()) {
			return refuse("it has to be: free <buffer>");
		}
		return Ok(Command{.kind = Command::Kind::Free, .number = *buffer});
	}
	if (name.equals("destroy")) {
		if (!words.next().empty()) {
			return refuse("it has to be: destroy");
		}
		return Ok(Command{.kind = Command::Kind::Destroy});
	}
	if (name.equals("prog")) {
		if (!words.next().empty()) {
			return refuse("it has to be: prog");
		}
		return Ok(Command{.kind = Command::Kind::MakeProgram});
	}
	if (name.equals("free-prog")) {
		auto const program = parseNumber<uint64>(words.next());
		if (!program || !words.next().empty()) {
			return refuse("it has to be: free-prog <program>");
		}
		return Ok(Command{.kind = Command::Kind::FreeProgram, .number = *program});
	}
	if (name.equals("queue")) {
		auto const order		= words.next();
		auto const isOutOfOrder = order.equals("out-of-order");
		if ((!isOutOfOrder && !order.empty() && !order.equals("in-order")) || !words.next().empty()) {
			return refuse("it has to be: queue [in-order|out-of-order]");
		}
		return Ok(Command{.kind = Command::Kind::MakeQueue, .isOutOfOrder = isOutOfOrder});
	}
	if (name.equals("free-queue")) {
		auto const queue = parseNumber<uint64>(words.next());
		if (!queue || !words.next().empty()) {
			return refuse("it has to be: free-queue <queue>");
		}
		return Ok(Command{.kind = Command::Kind::FreeQueue, .number = *queue});
	}

	return refuse("there is no such command");
}


gpud::Result<QueueCommand>
gpud::parseQueueCommand(StringView text) noexcept {
	auto line = takeLine(text, QueueCommand::MaxSize);
	if (!line) {
		return line.moveError();
	}

	auto	   words = Words{*line};
	auto const name	 = words.next();
	if (name.empty()) {
		return refuse("there is no command");
	}
	if (name.equals("dispatch")) {
		if (!text.endsWith('\n')) {
			return refuse("dispatch has to end with a newline, as it could be cut off");
		}
		auto kernel = DispatchParser{words}.parse();
		if (!kernel) {
			return kernel.moveError();
		}
		return Ok(QueueCommand{.kind = QueueCommand::Kind::Dispatch, .kernel = *kernel});
	}
	if (name.equals("reset")) {
		if (!words.next().empty()) {
			return refuse("it has to be: reset");
		}
		return Ok(QueueCommand{.kind = QueueCommand::Kind::Reset});
	}
	if (name.equals("cancel")) {
		if (!words.next().empty()) {
			return refuse("it has to be: cancel");
		}
		return Ok(QueueCommand{.kind = QueueCommand::Kind::Cancel});
	}

	return refuse("there is no such command");
}


gpud::Result<BuildCommand>
gpud::parseBuildCommand(StringView text) noexcept {
	constexpr auto Usage   = StringLiteral{"it has to be: format=<opencl-c|spirv> [options=<the rest of the line>]"};
	constexpr auto Options = StringLiteral{"options="};

	auto line = takeLine(text, BuildCommand::MaxSize);
	if (!line) {
		return line.moveError();
	}
	if ((*line).contains('\0')) {  // OpenCL would take the options to end there
		return refuse(Usage);
	}

	auto	   words  = Words{*line};
	auto const format = words.next();
	auto	   result = BuildCommand{};
	if (format.equals("format=spirv")) {
		result.format = BuildFormat::SpirV;
	} else if (!format.equals("format=opencl-c")) {
		return refuse(Usage);
	}

	auto const options = words.next();
	if (options.empty()) {
		return Ok(mv(result));
	}
	if (!options.startsWith(Options)) {
		return refuse(Usage);
	}
	auto const begin = static_cast<StringView::size_type>(options.data() - (*line).data() + Options.size());
	result.options	 = (*line).substring(begin);

	return Ok(mv(result));
}
