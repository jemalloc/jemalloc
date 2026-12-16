#include <algorithm>
#include <array>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

enum class Op { Alloc, Dalloc, Expand, Shrink, Failed };

struct Event {
	unsigned  arena;
	uintptr_t addr;
	uint64_t  nsecs;
	Op        op;
	size_t    size, usize;
	bool      slab;
	size_t    alignment;
	bool      zero, guarded;
	unsigned  pai;
	uint32_t  tid;
	size_t    line_number;
};

struct Allocation {
	size_t   index, size, usize;
	unsigned arena, pai;
	bool     slab, guarded;
};

template <typename T>
static T
number(const std::string &text) {
	size_t end;
	if (text.empty() || text[0] < '0' || text[0] > '9') {
		throw std::invalid_argument("Expected an unsigned integer");
	}
	auto n = std::stoull(text, &end);
	if (end != text.size() || n > std::numeric_limits<T>::max()) {
		throw std::invalid_argument("Invalid number: " + text);
	}
	return static_cast<T>(n);
}

static Op
operation(const std::string &probe) {
	if (probe == "pa_alloc") {
		return Op::Alloc;
	}
	if (probe == "pa_dalloc") {
		return Op::Dalloc;
	}
	if (probe == "pa_expand") {
		return Op::Expand;
	}
	if (probe == "pa_shrink") {
		return Op::Shrink;
	}
	if (probe == "pa_alloc_err") {
		return Op::Failed;
	}
	throw std::invalid_argument("Unexpected probe: " + probe);
}

static Event
parse_event(const std::string &line) {
	std::array<std::string, 12> fields;
	unsigned                    n = 0;
	size_t                      start = 0;
	for (;;) {
		if (n == fields.size()) {
			throw std::invalid_argument("Extra fields");
		}
		size_t comma = line.find(',', start);
		fields[n++] = line.substr(start, comma - start);
		if (comma == std::string::npos) {
			break;
		}
		start = comma + 1;
	}
	if (n < fields.size()) {
		throw std::invalid_argument("Missing fields");
	}
	Event e{};
	e.arena = number<unsigned>(fields[0]);
	e.addr = number<uintptr_t>(fields[1]);
	e.nsecs = number<uint64_t>(fields[2]);
	e.op = operation(fields[3]);
	e.size = number<size_t>(fields[4]);
	e.slab = number<bool>(fields[6]);
	e.alignment = number<size_t>(fields[7]);
	e.zero = number<bool>(fields[8]);
	e.guarded = number<bool>(fields[9]);
	e.pai = number<unsigned>(fields[10]);
	e.tid = number<uint32_t>(fields[11]);

	bool failed = e.op == Op::Failed;
	if (e.size == 0 || failed != (e.addr == 0)
	    || (failed ? e.pai != 2 : e.pai > 1)) {
		throw std::invalid_argument("Invalid PA extent fields");
	}
	if (e.op == Op::Alloc || failed) {
		e.usize = number<size_t>(fields[5]);
		if (e.usize == 0 || e.usize > e.size || e.alignment == 0
		    || (e.alignment & (e.alignment - 1)) != 0) {
			throw std::invalid_argument("Invalid PA allocation");
		}
	} else if (!fields[5].empty() || e.alignment != 0
	    || (e.op != Op::Expand && e.zero)
	    || (e.op != Op::Dalloc && (e.slab || e.guarded))) {
		throw std::invalid_argument("Invalid PA free or resize");
	}
	return e;
}

static void
process(std::ifstream &input, FILE *output, size_t &line_number) {
	fputs(
	    "shard_ind,operation,size_or_alloc_index,nsecs,is_frequent,"
	    "usize,resize_size,alignment,zero,guarded,pai,tid\n",
	    output);

	std::unordered_map<uintptr_t, Allocation> live;
	size_t allocations = 0, failed = 0, unmatched_frees = 0,
	       unmatched_resizes = 0;
	auto emit = [&](Event e) {
		line_number = e.line_number;
		unsigned op;
		size_t   value;
		if (e.op == Op::Alloc) {
			Allocation a{allocations++, e.size, e.usize, e.arena,
			    e.pai, e.slab, e.guarded};
			if (!live.emplace(e.addr, a).second) {
				throw std::invalid_argument(
				    "Duplicate live allocation");
			}
			op = 0;
			value = e.size;
		} else {
			auto it = live.find(e.addr);
			if (it == live.end()) {
				/* The allocation can predate capture. */
				if (e.op == Op::Dalloc) {
					unmatched_frees++;
				} else {
					unmatched_resizes++;
				}
				return;
			}
			Allocation &a = it->second;
			if (a.arena != e.arena || a.pai != e.pai
			    || a.guarded != e.guarded || a.slab != e.slab) {
				throw std::invalid_argument(
				    "Extent metadata mismatch");
			}
			value = a.index;
			if (e.op == Op::Dalloc) {
				if (a.size != e.size) {
					throw std::invalid_argument(
					    "Free size mismatch");
				}
				e.usize = a.usize;
				op = 1;
				live.erase(it);
			} else {
				size_t pad = a.size - a.usize;
				if (e.size <= pad
				    || (e.op == Op::Expand
				            ? e.size <= a.size
				            : e.size >= a.size)) {
					throw std::invalid_argument(
					    "Invalid resize size");
				}
				a.size = e.size;
				a.usize = e.usize = e.size - pad;
				op = 2;
			}
		}
		fprintf(output,
		    "%u,%u,%zu,%" PRIu64 ",%d,%zu,%zu,%zu,%d,%d,%u,%" PRIu32
		    "\n",
		    e.arena, op, value, e.nsecs, e.slab, e.usize,
		    op == 2 ? e.size : 0, e.alignment, e.zero, e.guarded, e.pai,
		    e.tid);
	};

	std::vector<Event> batch;

	auto is_resize = [](const Event &e) {
		return e.op == Op::Expand || e.op == Op::Shrink;
	};

	/*
	 * Per-CPU delivery can put reuse ahead of a free at the same timestamp.
	 * Emit the first eligible event, then retry the remaining records in
	 * file order. Leave ambiguous sequences with multiple frees or with
	 * both reuse and multiple resizes in file order.
	 */
	auto flush = [&]() {
		auto first = batch.begin();
		auto end = batch.end();
		bool has_resizes = batch.size() > 1
		    && std::any_of(first, end, is_resize);
		auto ready = [&](const Event &e) {
			auto a = live.find(e.addr);
			if (e.op == Op::Alloc) {
				return a == live.end();
			}
			if (!has_resizes || a == live.end()) {
				/* Don't pair an unmatched free with later reuse. */
				return e.op == Op::Dalloc;
			}
			auto   release = end;
			bool   reuse = false;
			size_t resizes = 0;
			bool   same_direction = true, closer = false;
			for (auto it = first; it != end; ++it) {
				if (it->addr != e.addr) {
					continue;
				}
				if (it->op == Op::Dalloc) {
					if (release != end) {
						return true;
					}
					release = it;
				} else if (it->op == Op::Alloc) {
					reuse = true;
				} else {
					++resizes;
					same_direction &= it->op == e.op;
					closer |= e.op == Op::Expand
					    ? it->size < e.size
					    : it->size > e.size;
				}
			}
			/*
			 * Consecutive grows or shrinks of a single allocation
			 * must visit the nearest size first.
			 */
			if (!reuse && same_direction && closer) {
				return false;
			}
			if (release == end || resizes == 0
			    || (reuse && resizes > 1)) {
				return true;
			}
			/*
			 * Finish resizes before freeing. With reuse and one
			 * resize, a free matching the live size must come first.
			 */
			bool free_first = reuse
			    && release->size == a->second.size;
			return free_first ? e.op == Op::Dalloc : is_resize(e);
		};
		while (end - first > 1) {
			auto it = std::find_if(first, end, ready);
			if (it == end) {
				break;
			}
			std::rotate(first, it, it + 1);
			emit(*first++);
		}
		/* Singletons and unresolved ties use the normal error checks. */
		for (; first != end; ++first) {
			emit(*first);
		}
		batch.clear();
	};

	size_t      input_line = line_number;
	uint64_t    previous = 0;
	std::string line;
	while (std::getline(input, line)) {
		line_number = ++input_line;
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		if (line.empty()) {
			continue;
		}
		Event e = parse_event(line);
		if (e.nsecs < previous) {
			throw std::invalid_argument(
			    "Sort records by timestamp first");
		}
		if (e.nsecs != previous) {
			flush();
			line_number = input_line;
		}
		previous = e.nsecs;
		if (e.op == Op::Failed) {
			failed++;
			continue;
		}
		e.line_number = line_number;
		batch.push_back(e);
	}
	flush();
	if (input.bad() || ferror(output)) {
		throw std::runtime_error("Trace input/output failure");
	}
	if (allocations == 0) {
		throw std::invalid_argument("No allocations to replay");
	}
	std::cout << "Unmatched frees: " << unmatched_frees
	          << "\nUnmatched resizes: " << unmatched_resizes
	          << "\nFailed PA allocations: " << failed << "\nExtracted "
	          << allocations - live.size() << " alloc/dalloc pairs\n";
}

int
main(int argc, char *argv[]) {
	if (argc != 3) {
		std::cerr << "Usage: " << argv[0] << " input.csv replay.csv\n";
		return 1;
	}

	size_t      line_number = 1;
	std::string temporary;
	FILE       *output = nullptr;
	try {
		std::ifstream input(argv[1]);
		std::string   header;
		if (!std::getline(input, header)) {
			throw std::runtime_error("Cannot read trace header");
		}
		if (!header.empty() && header.back() == '\r') {
			header.pop_back();
		}
		if (header != "arena_ind,addr,nsecs,probe,size,usize,is_frequent,"
		              "alignment,zero,guarded,pai,tid") {
			throw std::invalid_argument(
			    "Unexpected PA trace header");
		}
		struct stat src, dst;
		mode_t      mode;
		if (stat(argv[2], &dst) == 0) {
			if (!S_ISREG(dst.st_mode)
			    || (stat(argv[1], &src) == 0
			        && src.st_dev == dst.st_dev
			        && src.st_ino == dst.st_ino)) {
				throw std::invalid_argument(
				    "Replay output must be a separate regular file");
			}
			mode = dst.st_mode & 0777;
		} else {
			mode_t mask = umask(0);
			umask(mask);
			mode = 0666 & ~mask;
		}
		/* Publish only complete traces, even on a late metadata error. */
		std::string pattern = std::string(argv[2]) + ".XXXXXX";
		int         fd = mkstemp(&pattern[0]);
		if (fd == -1) {
			throw std::runtime_error("Cannot create replay file");
		}
		temporary.swap(pattern);
		output = fdopen(fd, "w");
		if (output == nullptr) {
			close(fd);
			throw std::runtime_error("Cannot open replay file");
		}
		process(input, output, line_number);
		if (fchmod(fd, mode) != 0) {
			throw std::runtime_error(
			    "Cannot set replay permissions");
		}
		int error = fclose(output);
		output = nullptr;
		if (error != 0 || rename(temporary.c_str(), argv[2]) != 0) {
			throw std::runtime_error("Cannot write replay file");
		}
		return 0;
	} catch (const std::exception &e) {
		if (output != nullptr) {
			fclose(output);
		}
		if (!temporary.empty()) {
			remove(temporary.c_str());
		}
		std::cerr << argv[1] << ':' << line_number << ": " << e.what()
		          << '\n';
		return 1;
	}
}
