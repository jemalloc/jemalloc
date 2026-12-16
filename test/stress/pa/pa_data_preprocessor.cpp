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

enum class Format { HPA, SEC, HPA_USIZE, PA };
enum class Op { Alloc, Dalloc, Expand, Shrink, Resize, Failed, Ignore };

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

static Format
parse_format(const std::string &name) {
	if (name == "pa") {
		return Format::PA;
	} else if (name == "hpa-usize") {
		return Format::HPA_USIZE;
	} else if (name == "hpa") {
		return Format::HPA;
	} else if (name == "sec") {
		return Format::SEC;
	}
	throw std::invalid_argument("Unknown trace format: " + name);
}

static unsigned
parse_header(Format format, const std::string &header) {
	if (format == Format::SEC) {
		return 10;
	}
	if (format == Format::HPA) {
		return 5;
	}
	if (format == Format::HPA_USIZE) {
		if (header == "shard_ind,addr,nsecs,probe,size,usize") {
			return 6;
		}
	} else {
		std::string pa =
		    "arena_ind,addr,nsecs,probe,size,usize,is_frequent";
		if (header == pa) {
			return 7;
		}
		pa += ",alignment,zero,guarded,pai";
		if (header == pa) {
			return 11;
		}
		if (header == pa + ",tid") {
			return 12;
		}
	}
	throw std::invalid_argument("Unexpected trace header");
}

static Op
operation(const std::string &probe, Format format, bool full_pa) {
	if (full_pa) {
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
	} else if (format == Format::SEC) {
		if (probe == "sec_alloc") {
			return Op::Alloc;
		}
		if (probe == "sec_dalloc") {
			return Op::Dalloc;
		}
	} else {
		if (probe == "hpa_alloc" || probe == "pa_hpa_alloc") {
			return Op::Alloc;
		}
		if (probe == "hpa_dalloc" || probe == "hpa_dalloc_err"
		    || probe == "pa_hpa_dalloc") {
			return Op::Dalloc;
		}
		if (format != Format::HPA) {
			if (probe == "hpa_expand") {
				return Op::Expand;
			}
			if (probe == "hpa_shrink") {
				return Op::Shrink;
			}
			if (probe == "pa_hpa_resize") {
				return Op::Resize;
			}
		}
	}
	if (format == Format::SEC || format == Format::HPA) {
		return Op::Ignore;
	}
	throw std::invalid_argument("Unexpected probe: " + probe);
}

using ArenaMap = std::unordered_map<uintptr_t, unsigned>;

static Event
parse_event(const std::string &line, Format format, unsigned columns,
    size_t page_size, ArenaMap &arenas) {
	std::array<std::string, 12> fields;
	unsigned                    n = 0;
	size_t                      start = 0;
	for (;;) {
		if (n == columns) {
			throw std::invalid_argument("Extra fields");
		}
		size_t comma = line.find(',', start);
		fields[n++] = line.substr(start, comma - start);
		if (comma == std::string::npos) {
			break;
		}
		start = comma + 1;
	}
	bool  sec = format == Format::SEC;
	bool  full_pa = columns >= 11;
	Event e{};
	e.op = operation(fields[sec ? 4 : 3], format, full_pa);
	e.nsecs = number<uint64_t>(fields[sec ? 3 : 2]);
	if (e.op == Op::Ignore) {
		return e;
	}
	if (n < columns && !(sec && e.op == Op::Dalloc && n >= 8)) {
		throw std::invalid_argument("Missing fields");
	}
	if (sec) {
		/* Legacy SEC traces identify the arena and extent by pointer. */
		uintptr_t key = fields[5].empty()
		    ? 0
		    : number<uintptr_t>(fields[5]);
		e.arena = arenas.emplace(key, arenas.size()).first->second;
		e.addr = fields[7].empty() ? 0 : number<uintptr_t>(fields[7]);
		if (e.op == Op::Alloc && e.addr == 0) {
			e.op = Op::Ignore; /* SEC miss. */
		} else if (e.op == Op::Alloc) {
			e.size = number<size_t>(fields[8]);
			e.slab = number<bool>(fields[9]);
		}
		return e;
	}
	e.arena = number<unsigned>(fields[0]);
	e.addr = number<uintptr_t>(fields[1]);
	e.size = number<size_t>(fields[4]);
	if (format == Format::HPA) {
		e.slab = true;
		return e;
	}
	e.usize = number<size_t>(fields[5]);
	bool failed = e.op == Op::Failed;
	if (e.usize == 0 || e.usize > e.size || failed != (e.addr == 0)) {
		throw std::invalid_argument("Invalid extent address or size");
	}
	if (format == Format::HPA_USIZE) {
		if (e.size % page_size != 0) {
			throw std::invalid_argument("Invalid HPA extent size");
		}
		e.slab = e.usize < 4 * page_size;
		return e;
	}
	e.slab = number<bool>(fields[6]);
	if (full_pa) {
		e.alignment = number<size_t>(fields[7]);
		e.zero = number<bool>(fields[8]);
		e.guarded = number<bool>(fields[9]);
		e.pai = number<unsigned>(fields[10]);
		if (columns == 12) {
			e.tid = number<uint32_t>(fields[11]);
		}
		bool alloc = e.op == Op::Alloc || failed;
		if ((failed ? e.pai != 2 : e.pai > 1)
		    || alloc != (e.alignment != 0)
		    || (e.alignment & (e.alignment - 1)) != 0
		    || (!alloc && e.op != Op::Expand && e.zero)
		    || (!alloc && e.op != Op::Dalloc && e.guarded)) {
			throw std::invalid_argument(
			    "Invalid PA request fields");
		}
	}
	return e;
}

static void
process(std::ifstream &input, FILE *output, Format format, unsigned columns,
    size_t page_size, size_t &line_number) {
	bool has_usize = format == Format::PA || format == Format::HPA_USIZE;
	bool full_pa = columns >= 11;
	fprintf(output,
	    "shard_ind,operation,size_or_alloc_index,nsecs,is_frequent%s%s%s\n",
	    has_usize ? ",usize,resize_size" : "",
	    full_pa ? ",alignment,zero,guarded,pai" : "",
	    columns == 12 ? ",tid" : "");

	ArenaMap                                  arenas;
	std::unordered_map<uintptr_t, Allocation> live;
	size_t allocations = 0, failed = 0, unmatched_frees = 0,
	       unmatched_resizes = 0, ignored = 0, duplicates = 0;
	uint64_t    previous = 0;
	std::string line;
	while (std::getline(input, line)) {
		line_number++;
		if (!line.empty() && line.back() == '\r') {
			line.pop_back();
		}
		if (line.empty()) {
			continue;
		}
		Event e = parse_event(line, format, columns, page_size, arenas);
		if (e.nsecs < previous) {
			throw std::invalid_argument(
			    "Sort records by timestamp first");
		}
		previous = e.nsecs;
		if (e.op == Op::Ignore) {
			ignored++;
			continue;
		}
		if (e.op == Op::Failed) {
			failed++;
			continue;
		}

		unsigned op;
		size_t   value;
		if (e.op == Op::Alloc) {
			Allocation a{allocations++, e.size, e.usize, e.arena,
			    e.pai, e.slab, e.guarded};
			auto       inserted = live.emplace(e.addr, a);
			if (!inserted.second) {
				if (has_usize) {
					throw std::invalid_argument(
					    "Duplicate live allocation");
				}
				/* Older probes could omit the matching free. */
				inserted.first->second = a;
				duplicates++;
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
				continue;
			}
			Allocation &a = it->second;
			if (a.arena != e.arena || a.pai != e.pai
			    || a.guarded != e.guarded) {
				throw std::invalid_argument(
				    "Extent ownership or guards changed");
			}
			value = a.index;
			if (e.op == Op::Dalloc) {
				/* A physical HPA extent can change users in the SEC. */
				if ((has_usize && a.size != e.size)
				    || (format == Format::PA
				        && (a.usize != e.usize
				            || a.slab != e.slab))) {
					throw std::invalid_argument(
					    "Free metadata mismatch");
				}
				e.slab = a.slab;
				e.usize = a.usize;
				op = 1;
				live.erase(it);
			} else {
				if (a.size == e.size
				    || (e.op == Op::Expand && e.size < a.size)
				    || (e.op == Op::Shrink && e.size > a.size)
				    || (format == Format::PA
				        && (a.slab || e.slab
				            || a.size - a.usize
				                != e.size - e.usize))) {
					throw std::invalid_argument(
					    "Resize metadata mismatch");
				}
				a.size = e.size;
				a.usize = e.usize;
				a.slab = e.slab = false;
				op = 2;
			}
		}
		fprintf(output, "%u,%u,%zu,%" PRIu64 ",%d", e.arena, op, value,
		    e.nsecs, e.slab);
		if (has_usize) {
			fprintf(
			    output, ",%zu,%zu", e.usize, op == 2 ? e.size : 0);
		}
		if (full_pa) {
			fprintf(output, ",%zu,%d,%d,%u", e.alignment, e.zero,
			    e.guarded, e.pai);
		}
		if (columns == 12) {
			fprintf(output, ",%" PRIu32, e.tid);
		}
		fputc('\n', output);
	}
	if (input.bad() || ferror(output)) {
		throw std::runtime_error("Trace input/output failure");
	}
	if (allocations == 0) {
		throw std::invalid_argument("No allocations to replay");
	}
	if (!has_usize) {
		std::cout << "Ignored legacy events: " << ignored
		          << "\nReplaced legacy allocations: " << duplicates
		          << '\n';
	}
	std::cout << "Unmatched frees: " << unmatched_frees
	          << "\nUnmatched resizes: " << unmatched_resizes
	          << "\nFailed PA allocations: " << failed << "\nExtracted "
	          << allocations - duplicates - live.size()
	          << " alloc/dalloc pairs\n";
}

int
main(int argc, char *argv[]) {
	if (argc < 4 || argc > 5) {
		std::cerr
		    << "Usage: " << argv[0]
		    << " <pa|hpa-usize|hpa|sec> input.csv replay.csv [page_size]\n";
		return 1;
	}

	size_t      line_number = 1;
	std::string temporary;
	FILE       *output = nullptr;
	try {
		Format format = parse_format(argv[1]);
		size_t page_size = argc == 5 ? number<size_t>(argv[4]) : 4096;
		if (page_size == 0
		    || page_size > std::numeric_limits<size_t>::max() / 4
		    || (page_size & (page_size - 1)) != 0) {
			throw std::invalid_argument(
			    "Expected a power-of-two trace page size");
		}
		std::ifstream input(argv[2]);
		std::string   header;
		if (!std::getline(input, header)) {
			throw std::runtime_error("Cannot read trace header");
		}
		if (!header.empty() && header.back() == '\r') {
			header.pop_back();
		}
		unsigned    columns = parse_header(format, header);
		struct stat src, dst;
		mode_t      mode;
		if (stat(argv[3], &dst) == 0) {
			if (!S_ISREG(dst.st_mode)
			    || (stat(argv[2], &src) == 0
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
		std::string pattern = std::string(argv[3]) + ".XXXXXX";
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
		process(input, output, format, columns, page_size, line_number);
		if (fchmod(fd, mode) != 0) {
			throw std::runtime_error(
			    "Cannot set replay permissions");
		}
		int error = fclose(output);
		output = nullptr;
		if (error != 0 || rename(temporary.c_str(), argv[3]) != 0) {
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
		std::cerr << argv[2] << ':' << line_number << ": " << e.what()
		          << '\n';
		return 1;
	}
}
