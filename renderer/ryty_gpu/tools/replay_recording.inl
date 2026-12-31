// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: of tools/replay.cpp: saving a running game's memory from outside, and playing a recorded picture.

// ---- the memory of the game, saved ----

/// memory.idx: a line for each. 'm': committed pages of one kind; 'd': bytes that are not all zero, and where memory.bin has them.
constexpr u64 kArena = 0x200000000, kArenaEnd = 0xfc00000000;
constexpr u64 kBlock = 64 << 10;

/// Stops a process as long as it lives. If this program ends, however that is, Windows lets the other one go on.
class Stop {
public:
    explicit Stop(HANDLE process_) : process{process_} {
        const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        const auto create = reinterpret_cast<LONG(NTAPI*)(HANDLE*, ACCESS_MASK, void*, HANDLE, u64)>(GetProcAddress(nt, "NtCreateProcessStateChange"));
        change = reinterpret_cast<LONG(NTAPI*)(HANDLE, HANDLE, u32, void*, SIZE_T, u64)>(GetProcAddress(nt, "NtChangeProcessState"));
        if (!create || !change || create(&handle, MAXIMUM_ALLOWED, nullptr, process, 0) < 0) {
            handle = nullptr;
            return;
        }
        stopped = change(handle, process, 0, nullptr, 0, 0) >= 0;
    }
    ~Stop() {
        End();
    }
    void End() {
        if (stopped) change(handle, process, 1, nullptr, 0, 0);
        if (handle) CloseHandle(handle);
        stopped = false, handle = nullptr;
    }
    bool Holds() const {
        return stopped;
    }

private:
    HANDLE process{}, handle{};
    LONG(NTAPI* change)(HANDLE, HANDLE, u32, void*, SIZE_T, u64) = nullptr;
    bool stopped{};
};

bool AllZero(const std::uint8_t* at, u64 size) {
    return at[0] == 0 && std::memcmp(at, at + 1, size - 1) == 0;
}

/// The window the runtime leaves to the graphics driver (RYTY_INTEROP_BASE): nothing of the game's lies there, and some of it reads
/// at a tenth of the speed of memory.
constexpr u64 kDrivers = 0x8000000000, kDriversEnd = 0x9000000000;
constexpr u32 kFiles = 4; ///< memory-0.bin and so on, each written by a thread of its own

/// Of a series: what changed in the memory between the picture before and this one, as memory.idx.
std::string ChangesName(u32 number) {
    std::array<char, 32> name;
    std::snprintf(name.data(), name.size(), "changes-%03u.idx", number);
    return name.data();
}

/// Saves the memory of one game: all of it, and for a series what differs from the save before, page by page.
class Saver {
public:
    Saver(const std::filesystem::path& folder_, DWORD game) : folder{folder_}, process{OpenProcess(PROCESS_ALL_ACCESS, FALSE, game)} {
        ready = process != nullptr;
        for (u32 i = 0; i < kFiles; ++i) {
            auto& writer = writers[i];
            // Past Windows' cache: beside the game there is no room for it.
            writer.file = CreateFileW((folder / ("memory-" + std::to_string(i) + ".bin")).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING, nullptr);
            writer.piece = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kPiece, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
            writer.index.reserve(4 << 20);
            ready &= writer.file != INVALID_HANDLE_VALUE && writer.piece != nullptr;
        }
    }
    ~Saver() {
        for (auto& writer : writers) {
            if (writer.file != INVALID_HANDLE_VALUE) CloseHandle(writer.file);
            if (writer.piece) VirtualFree(writer.piece, 0, MEM_RELEASE);
        }
        if (process) CloseHandle(process);
    }
    Saver(const Saver&) = delete;
    Saver& operator=(const Saver&) = delete;

    bool Save(RytyReplay::Share& share);

private:
    static constexpr u64 kPiece = 4 << 20;
    static constexpr u64 kPage = 4096;
    struct Writer {
        HANDLE file = INVALID_HANDLE_VALUE;
        std::uint8_t* piece{};
        std::string index;
        u64 written{}, lost{};
    };
    struct Piece {
        u64 begin, size;
    };
    struct Closed {
        u64 begin, size;
        DWORD old;
    };
    using Hashes = std::array<u64, 512>; ///< of 2 MB, 0: not saved yet

    std::filesystem::path folder;
    HANDLE process{};
    std::array<Writer, kFiles> writers;
    std::unordered_map<u64, std::unique_ptr<Hashes>> hashes;
    std::vector<Piece> committed_before;
    bool ready{};
};

bool Saver::Save(RytyReplay::Share& share) {
    const u32 number = share.number;
    ULARGE_INTEGER room{};
    if (!GetDiskFreeSpaceExW(folder.c_str(), &room, nullptr, nullptr) || room.QuadPart < u64{20} << 30) {
        std::printf("less than 20 GB free there: not saved\n");
        return false;
    }
    std::uint32_t asked = RytyReplay::Asked;
    if (!ready || !share.state.compare_exchange_strong(asked, RytyReplay::Copying)) {
        std::printf(ready ? "the game did not wait\n" : "the files or the process cannot be opened\n");
        return false;
    }
    std::vector<Piece> pieces, committed_now;
    std::vector<Closed> closed;
    pieces.reserve(1 << 17), closed.reserve(1 << 16), committed_now.reserve(1 << 12);
    std::string index;
    index.reserve(number == 0 ? 8 << 20 : 1 << 20);
    u64 committed = 0, slow = 0, written_before = 0;
    for (auto& writer : writers) written_before += writer.written, writer.index.clear();
    std::atomic<bool> good = true;
    const u64 from = GetTickCount64();
    {
        Stop stop{process};
        if (!stop.Holds()) {
            std::printf("the game cannot be stopped from outside on this Windows\n");
            good = false;
        }
        if (const char* const die = std::getenv("RYTY_REPLAY_DIE"); die && die[0] == '1') { // recordtest --die
            Say("the helper dies while the game stands");
            Sleep(1000);
            End(Failed);
        }
        std::array<char, 96> line;
        const auto range = [&](u64 begin, u64 end) {
            for (u64 at = begin; good && at < end;) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQueryEx(process, reinterpret_cast<void*>(at), &info, sizeof(info))) break;
                const u64 first = std::max(at, u64(info.BaseAddress)), last = std::min(end, u64(info.BaseAddress) + info.RegionSize);
                at = last;
                if (info.State != MEM_COMMIT || (info.Protect & PAGE_GUARD) != 0) continue;
                if ((info.Protect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) != 0) { // a driver's
                    slow += last - first;
                    continue;
                }
                committed += last - first;
                if (number == 0) {
                    index.append(line.data(), size_t(std::snprintf(line.data(), line.size(), "m %llx %llx %lx %lx\n", first, last - first, info.Protect, info.Type)));
                }
                if (!committed_now.empty() && committed_now.back().begin + committed_now.back().size == first) {
                    committed_now.back().size += last - first;
                } else {
                    committed_now.push_back({first, last - first});
                }
                // Pages the renderer watches are closed. The game stands still: nobody sees them open.
                if ((info.Protect & 0xff) == PAGE_NOACCESS || (info.Protect & 0xff) == PAGE_EXECUTE) {
                    DWORD old = 0;
                    if (VirtualProtectEx(process, reinterpret_cast<void*>(first), last - first, PAGE_READONLY, &old)) closed.push_back({first, last - first, old});
                }
                for (u64 part = first; part < last; part += kPiece) pieces.push_back({part, std::min(kPiece, last - part)});
                for (u64 group = first >> 21; group <= (last - 1) >> 21; ++group) {
                    if (auto& of = hashes[group]; !of) of = std::make_unique<Hashes>();
                }
            }
        };
        range(kImage, kImage + kImageSize);
        range(kArena, kDrivers);
        range(kDriversEnd, kArenaEnd);
        std::atomic<size_t> next{0};
        const auto work = [&](u32 of) {
            auto& writer = writers[of];
            std::array<char, 96> text;
            for (size_t i = 0; good && (i = next.fetch_add(1)) < pieces.size();) {
                const auto [begin, size] = pieces[i];
                SIZE_T got = 0;
                if (!ReadProcessMemory(process, reinterpret_cast<void*>(begin), writer.piece, size, &got) || got != size) {
                    writer.lost += size;
                    continue;
                }
                std::array<bool, kPiece / kPage> wanted{};
                for (u64 page = 0; page < size; page += kPage) {
                    u64& known = (*hashes.find((begin + page) >> 21)->second)[(begin + page) >> 12 & 511]; // (each thread has pages of its own)
                    const u64 now = XXH3_64bits(writer.piece + page, kPage);
                    // The first time zeros are left out: that is what a replay's memory holds.
                    wanted[page / kPage] = known == 0 ? !AllZero(writer.piece + page, kPage) : known != now;
                    known = now;
                }
                const u64 step = number == 0 ? kBlock : kPage;
                const auto want = [&](u64 block) {
                    const auto first = wanted.begin() + block / kPage;
                    return std::any_of(first, first + (std::min(step, size - block) + kPage - 1) / kPage, [](bool one) { return one; });
                };
                for (u64 block = 0; block < size;) {
                    if (!want(block)) {
                        block += step;
                        continue;
                    }
                    u64 behind = block + step;
                    while (behind < size && want(behind)) behind += step;
                    const u64 bytes = std::min(behind, size) - block;
                    DWORD done = 0;
                    if (!WriteFile(writer.file, writer.piece + block, DWORD(bytes), &done, nullptr) || done != bytes) good = false;
                    writer.index.append(text.data(), size_t(std::snprintf(text.data(), text.size(), "d %llx %llx %llx %x\n", begin + block, bytes, writer.written, of)));
                    writer.written += bytes;
                    block = behind;
                }
                // The game must not stand longer than its own waits last.
                if (GetTickCount64() - from > 25000 && good.exchange(false)) std::printf("not through after 25 s: given up\n");
            }
        };
        {
            std::vector<std::jthread> threads;
            for (u32 i = 0; i < kFiles; ++i) threads.emplace_back(work, i);
        }
        for (auto& [begin, size, old] : closed) VirtualProtectEx(process, reinterpret_cast<void*>(begin), size, old, &old);
    }
    const u64 stood = GetTickCount64() - from;
    if (number != 0 && !std::ranges::equal(committed_now, committed_before, [](const Piece& a, const Piece& b) { return a.begin == b.begin && a.size == b.size; })) {
        std::array<char, 96> line;
        for (const auto& [begin, size] : committed_now) index.append(line.data(), size_t(std::snprintf(line.data(), line.size(), "m %llx %llx 0 0\n", begin, size)));
    }
    committed_before = std::move(committed_now);
    u64 written = 0, lost = 0;
    for (const auto& writer : writers) index += writer.index, written += writer.written, lost += writer.lost;
    std::ofstream{folder / (number == 0 ? std::string{"memory.idx"} : ChangesName(number)), std::ios::binary} << index;
    share.bytes = written - written_before;
    if (number == 0) {
        std::printf("%s: %llu MB committed, %llu MB written, %llu KB could not be read, %llu MB of a driver's left out; the game stood for %.1f s\n",
                    good ? "saved" : "NOT saved", committed >> 20, written >> 20, lost >> 10, slow >> 20, double(stood) / 1000);
    } else {
        std::printf("%s %u: %.1f MB changed, the game stood for %.2f s\n", good ? "picture" : "NOT saved: picture", number, double(share.bytes) / (1 << 20), double(stood) / 1000);
    }
    std::fflush(stdout);
    return good;
}

/// Waits for the renderer in the game to ask, until it is ended itself or, with --once, has saved one.
int Record(bool once, bool series) {
    const u32 last = series ? RytyReplay::kNoMore : 0; // --once: ends after that one
    std::unique_ptr<Saver> saver;
    const HANDLE file = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(RytyReplay::Share), RytyReplay::kShareName);
    if (!file || GetLastError() == ERROR_ALREADY_EXISTS) Fail("another ryty-replay is waiting already");
    auto* const share = static_cast<RytyReplay::Share*>(MapViewOfFile(file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RytyReplay::Share)));
    if (!share) Fail("no shared memory");
    share->version = RytyReplay::kShareVersion;
    share->helper = GetCurrentProcessId();
    Say("waiting for the game to ask");
    while (true) {
        if (share->state == RytyReplay::Asked) {
            bool saved = false;
            if (share->number == RytyReplay::kNoMore) {
                saver.reset();
                std::uint32_t asked = RytyReplay::Asked;
                saved = share->state.compare_exchange_strong(asked, RytyReplay::Copying);
            } else {
                if (share->number == 0) saver = std::make_unique<Saver>(share->folder, share->process);
                if (saver) saved = saver->Save(*share);
            }
            std::uint32_t copying = RytyReplay::Copying;
            share->state.compare_exchange_strong(copying, saved ? RytyReplay::Done : RytyReplay::Failed);
            if (once && share->number == last) {
                Sleep(500);
                return saved ? Equal : Failed;
            }
        }
        Sleep(1);
    }
}

// ---- a recorded picture, played ----

struct Mapped {
    u64 begin, end;
};

/// In one or in several that touch.
bool IsMapped(const std::vector<Mapped>& mapped, u64 at, u64 size) {
    auto it = std::ranges::upper_bound(mapped, at, {}, &Mapped::begin);
    if (it == mapped.begin()) return false;
    for (u64 end = std::prev(it)->end; at + size > end; ++it) {
        if (it == mapped.end() || it->begin != end) return false;
        end = it->end;
    }
    return true;
}

/// The picture whose end a series is played from: the card's pictures and memory are of that moment.
u32 StartOf(const std::filesystem::path& folder) {
    u32 start = 0;
    std::ifstream{folder / "start.txt"} >> start;
    return start;
}

/// Where the files have each page as it was at the end of the last picture that was laid; one that is not here was empty.
struct Versions {
    std::unordered_map<u64, std::pair<u64, u32>> pages; ///< place, file
    std::set<u64> touched; ///< by the series
    void Read(const std::filesystem::path& name) {
        std::ifstream index{name};
        std::string kind;
        for (u64 to = 0, size = 0, from = 0, of = 0; index >> kind >> std::hex >> to >> size >> from >> of;) {
            if (kind != "d") continue;
            for (u64 at = 0; at < size; at += 4096) {
                if (!pages.insert_or_assign(to + at, std::pair{from + at, u32(of)}).second || name.filename() != "memory.idx") touched.insert(to + at);
            }
        }
    }
};

/// The memory as it was at the end of the picture a series starts from. `again`: it has been played on since.
void LayMemory(const Options& options, const std::vector<Mapped>& mapped, const std::set<u64>& game_pages, bool again) {
    const auto& folder = options.recording;
    const auto there = [&](u64 at, u64 size) {
        if (at >= kImage && at + size <= kImage + kImageSize) return true;
        return IsMapped(mapped, at, size);
    };
    Versions versions;
    versions.Read(folder / "memory.idx");
    for (u32 number = 1; number <= StartOf(folder); ++number) versions.Read(folder / ChangesName(number)); // each page as it was last
    if (again) { // what was empty is empty again
        for (const auto& [begin, end] : mapped) {
            for (u64 at = begin; at < end; at += 4096) {
                const auto* const page = reinterpret_cast<const u64*>(at);
                if (!versions.pages.contains(at) && std::any_of(page, page + 512, [](u64 word) { return word != 0; })) std::memset(reinterpret_cast<void*>(at), 0, 4096);
            }
        }
    }
    {
        std::array<std::vector<std::pair<u64, u64>>, kFiles> parts; ///< of each file: place, page
        for (const auto& [at, place] : versions.pages) {
            if (there(at, 4096)) parts[place.second % kFiles].emplace_back(place.first, at);
        }
        std::vector<std::jthread> threads;
        for (u32 number = 0; number < kFiles; ++number) {
            threads.emplace_back([&, number] {
                std::ifstream file{folder / ("memory-" + std::to_string(number) + ".bin"), std::ios::binary};
                auto& pages = parts[number];
                std::ranges::sort(pages);
                std::vector<char> bytes;
                for (size_t first = 0; first < pages.size();) {
                    size_t behind = first + 1;
                    while (behind < pages.size() && behind - first < 1024 && pages[behind].first == pages[behind - 1].first + 4096) ++behind;
                    bytes.resize((behind - first) * 4096);
                    if (!file.seekg(std::streamoff(pages[first].first)) || !file.read(bytes.data(), std::streamsize(bytes.size()))) Fail("the memory's files end early");
                    for (size_t i = first; i < behind; ++i) std::memcpy(reinterpret_cast<void*>(pages[i].second), bytes.data() + (i - first) * 4096, 4096);
                    first = behind;
                }
            });
        }
    }
    // What the card held newer than that, over it.
    if (std::ifstream card{folder / "card-memory.bin", std::ios::binary}; card && !options.no_card) {
        std::array<u64, 4> laid{};
        u64 no_place = 0, the_games = 0;
        std::vector<char> bytes;
        for (RytyReplay::CardMemory head; card.read(reinterpret_cast<char*>(&head), sizeof(head));) {
            if (head.kind > 3 || (options.card_kinds >> head.kind & 1) == 0) {
                card.seekg(std::streamoff(head.bytes), std::ios::cur);
                continue;
            }
            bytes.resize(head.bytes);
            card.read(bytes.data(), std::streamsize(head.bytes));
            for (u64 done = 0; done < head.bytes;) { // by pages
                const u64 at = head.address + done, size = std::min((at | 4095) + 1 - at, head.bytes - done);
                if (game_pages.contains(at >> 12)) {
                    the_games += size;
                } else if (!there(at, size)) {
                    no_place += size;
                } else {
                    std::memcpy(reinterpret_cast<void*>(at), bytes.data() + done, size);
                    laid[head.kind] += size;
                }
                done += size;
            }
        }
        std::printf("the card's, laid over it: %llu MB of buffers, %llu MB of buffers it may have written, %llu MB of pictures; %llu MB have no place, %llu KB are the game's\n",
                    laid[1] >> 20, laid[2] >> 20, laid[3] >> 20, no_place >> 20, the_games >> 10);
    }
}

/// The recorded memory at its own addresses. Two addresses of the same direct memory become two memories here.
std::vector<Mapped> LoadMemory(const Guest& guest, const Options& options, const std::set<u64>& game_pages) {
    const auto& folder = options.recording;
    std::ifstream index{folder / "memory.idx"};
    std::vector<Mapped> wanted;
    struct Bytes {
        u64 to, size, from;
        u32 file;
    };
    std::vector<Bytes> bytes;
    constexpr u64 kPage = 16 << 10;
    std::vector<Mapped> ranges;
    const auto read = [&](std::ifstream& from, bool first) {
        std::string kind;
        while (from >> kind >> std::hex) {
            u64 a = 0, b = 0, c = 0;
            if (kind == "m") {
                u64 protect = 0, type = 0;
                from >> a >> b >> protect >> type;
                if (a >= kArena) ranges.push_back({a & ~(kPage - 1), (a + b + kPage - 1) & ~(kPage - 1)}); // (the game's program: below)
            } else {
                u32 number = 0;
                from >> a >> b >> c >> number;
                if (first) bytes.push_back({a, b, c, number});
            }
        }
    };
    read(index, true);
    for (u32 number = 1;; ++number) { // what a series maps later is there from the start
        std::ifstream changes{folder / ChangesName(number)};
        if (!changes) break;
        read(changes, false);
    }
    std::ranges::sort(ranges, {}, &Mapped::begin);
    for (const auto& [begin, end] : ranges) {
        if (!wanted.empty() && begin <= wanted.back().end) {
            wanted.back().end = std::max(wanted.back().end, end);
        } else {
            wanted.push_back({begin, end});
        }
    }
    if (wanted.empty()) Fail("no memory.idx in " + folder.string());
    std::vector<Mapped> mapped;
    u64 missing = 0, total = 0;
    // A range that cannot be had whole is tried in halves: two mappings of the game's that touch may lie in different windows of the
    // address space, and a page the runtime keeps to itself must not cost all of its neighbours.
    const auto map = [&](auto&& self, u64 begin, u64 end) -> void {
        const u64 size = end - begin;
        s64 place = -1;
        void* at = reinterpret_cast<void*>(begin);
        const int allocated = guest.allocate(0, s64{13824} << 20, size, 0, 3, &place);
        const int there = allocated == 0 ? guest.map(&at, size, 0x33, 0x10, place, 0) : allocated;
        if (there == 0 && u64(at) == begin) {
            mapped.push_back({begin, end});
            total += size;
            return;
        }
        if (size <= kPage) {
            missing += size;
            std::printf("not mapped: %#llx+%#llx (%#x)\n", begin, size, u32(there));
            return;
        }
        // At a round address, if there is one between.
        u64 middle = 0;
        for (u64 round = u64{1} << 36; middle <= begin || middle >= end; round >>= 1) middle = (end - 1) & ~(round - 1);
        self(self, begin, middle);
        self(self, middle, end);
    };
    for (const auto& [begin, end] : wanted) map(map, begin, end);
    std::ranges::sort(mapped, {}, &Mapped::begin);
    if (!VirtualAlloc(reinterpret_cast<void*>(kImage), kImageSize, MEM_COMMIT, PAGE_READWRITE)) Fail("no memory for the game's program");
    LayMemory(options, mapped, game_pages, false);
    std::printf("memory: %llu MB in %zu pieces; %llu MB could not be mapped\n", total >> 20, mapped.size(), missing >> 20);
    return mapped;
}

struct Recorded {
    std::vector<std::uint8_t> data;
    std::vector<std::pair<RytyReplay::Event, const std::uint8_t*>> events;

    template <typename Body>
    static Body As(const std::uint8_t* body) {
        Body to;
        std::memcpy(&to, body, sizeof(to));
        return to;
    }
};

std::filesystem::path PictureFile(const std::filesystem::path& folder, u32 number) {
    std::array<char, 32> name;
    std::snprintf(name.data(), name.size(), number == 0 ? "picture.bin" : "picture-%03u.bin", number);
    return folder / name.data();
}

Recorded ReadPicture(const std::filesystem::path& folder, u32 number = 0) {
    Recorded recorded;
    std::ifstream file{PictureFile(folder, number), std::ios::binary};
    std::error_code none;
    if (const auto size = std::filesystem::file_size(PictureFile(folder, number), none); file && !none) {
        recorded.data.resize(size);
        file.read(reinterpret_cast<char*>(recorded.data.data()), std::streamsize(size));
    }
    RytyReplay::Head head{};
    if (recorded.data.size() < sizeof(head)) Fail("no picture.bin in " + folder.string());
    std::memcpy(&head, recorded.data.data(), sizeof(head));
    if (std::memcmp(head.name, RytyReplay::kName, sizeof(head.name)) != 0 || head.version != RytyReplay::kVersion) Fail("picture.bin is of another version");
    if (!RytyReplay::ForEachEvent(recorded.data.data() + head.head_bytes, recorded.data.size() - head.head_bytes,
                                  [&](const RytyReplay::Event& event, const std::uint8_t* body) { recorded.events.emplace_back(event, body); })) {
        Fail("picture.bin ends early");
    }
    return recorded;
}

/// What each named thread of this process has worked so far, in milliseconds (a thread that waits in a loop counts as working).
std::map<std::string, double> ThreadWork() {
    std::map<std::string, double> work;
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{.dwSize = sizeof(entry)};
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
        const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (!thread) continue;
        PWSTR name = nullptr;
        FILETIME made, ended, kernel, user;
        if (SUCCEEDED(GetThreadDescription(thread, &name)) && name && *name && GetThreadTimes(thread, &made, &ended, &kernel, &user)) {
            const auto ms = [](const FILETIME& time) { return double(u64{time.dwHighDateTime} << 32 | time.dwLowDateTime) / 1e4; };
            work[std::filesystem::path{name}.string()] += ms(kernel) + ms(user);
        }
        if (name) LocalFree(name);
        CloseHandle(thread);
    }
    CloseHandle(all);
    return work;
}

struct Queue {
    RytyReplay::QueueState state;
    u32 number;
};
/// A compute queue's command buffer as it was decoded.
struct HeldWords {
    u64 address;
    u32 queue, words;
    const std::uint8_t* data;
};
struct LabelCame {
    u64 number, address;
    u32 bytes;
    const std::uint8_t* value;
    bool tells; ///< its value differs from the one before, so that it can be seen to have come
    const std::uint8_t* before; ///< what lay there when it was decoded, `before_bytes`
    u32 before_bytes;
};

/// One recorded picture, read.
struct Scene {
    explicit Scene(Recorded&& from);

    Recorded recorded;
    std::vector<Queue> queues;
    std::map<s32, std::vector<RytyReplay::DisplaySlot>> groups;
    RytyReplay::SignalState signals{};
    std::vector<s32> flips;
    s32 shown = 0;
    u64 flip_labels = 0; ///< where they lay in the game
    std::map<std::pair<u32, u64>, std::vector<HeldWords>> held; ///< by queue and address, in the order they were decoded
    std::vector<LabelCame> labels;
    std::unordered_map<u64, std::vector<u32>> labels_in; ///< by page: numbers in `labels`, in their order
    std::set<u64> later;   ///< pages the game wrote after this picture's last submission
    std::set<u64> written; ///< pages the game wrote before one of its submissions: each gets its bytes just before that one
};

Scene::Scene(Recorded&& from) : recorded{std::move(from)} {
    using RytyReplay::Kind;
    bool signals_known = false;
    for (const auto& [event, body] : recorded.events) {
        switch (Kind(event.kind)) {
        case Kind::Queue: queues.push_back({Recorded::As<RytyReplay::QueueState>(body), event.queue}); break;
        case Kind::Display: {
            const auto display = Recorded::As<RytyReplay::DisplayState>(body);
            shown = std::max(display.shown, 0), flip_labels = display.labels;
            break;
        }
        case Kind::Slot: {
            const auto slot = Recorded::As<RytyReplay::DisplaySlot>(body);
            groups[slot.group].push_back(slot);
            break;
        }
        case Kind::Signals:
            if (!signals_known) signals = Recorded::As<RytyReplay::SignalState>(body), signals_known = true;
            break;
        case Kind::Flip: flips.push_back(Recorded::As<RytyReplay::FlipCall>(body).index); break;
        // GT7 writes the memory of a compute queue's command buffers again within a picture. Each gets its words back just before it
        // is handed in, and only once the queue that read the ones before is through with them.
        case Kind::CommandBuffer: {
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            if ((commands.flags & RytyReplay::Held) != 0) {
                held[{event.queue, commands.address}].push_back({commands.address, event.queue, commands.words, body + sizeof(commands)});
            }
            break;
        }
        case Kind::Memory: {
            const auto write = Recorded::As<RytyReplay::MemoryWrite>(body);
            for (u64 page = write.address; page < write.address + write.bytes; page += 4096) written.insert(page);
            break;
        }
        // The same pages hold labels first: the game waits until the card has written those before it puts commands there. A label
        // that came later would lie in the middle of them.
        case Kind::Label: {
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            const auto* const value = body + sizeof(label);
            if (label.bytes != 0 && label.address >= kArena) {
                labels.push_back({event.number, label.address, label.bytes, value, label.before_bytes < label.bytes || std::memcmp(value, value + label.bytes, label.bytes) != 0,
                                  value + label.bytes, label.before_bytes});
            }
            break;
        }
        default: break;
        }
    }
    for (u32 i = 0; i < labels.size(); ++i) labels_in[labels[i].address >> 12].push_back(i);
    // A queue begins where its first work does. (Recorded while a loop of this program ran, it stood where the loop before ended.)
    for (auto& queue : queues) {
        for (const auto& [event, body] : recorded.events) {
            if (Kind(event.kind) != Kind::DingDong || event.queue != queue.number) continue;
            queue.state.next = queue.state.read_value = Recorded::As<RytyReplay::DingDongHead>(body).from;
            break;
        }
    }
}

/// The pages the recorder looked at before each submission of a picture (looked-NNN.idx), as ranges.
std::vector<Mapped> ReadLooked(const std::filesystem::path& folder, u32 number) {
    std::array<char, 32> name;
    std::snprintf(name.data(), name.size(), "looked-%03u.idx", number);
    std::ifstream index{folder / name.data()};
    if (!index) Fail(std::string{"no "} + name.data() + ": a recording from before 26 December, evening, cannot be played as a series");
    std::vector<Mapped> looked;
    for (u64 begin = 0, size = 0; index >> std::hex >> begin >> size;) looked.push_back({begin, begin + size});
    return looked;
}

/// RYTY_REPLAY_START=1: whether the flight begins with the memory the careful run began with. Fingerprints of each page.
struct Beginning {
    const bool on = std::getenv("RYTY_REPLAY_START") != nullptr;
    std::unordered_map<u64, u64> pages;
    void Look(const std::vector<Mapped>& mapped, const char* when) {
        if (!on) return;
        const bool first = pages.empty();
        u64 looked = 0, other = 0;
        for (const auto& [begin, end] : mapped) {
            for (u64 page = begin; page < end; page += 4096) {
                const u64 now = XXH3_64bits(reinterpret_cast<const void*>(page), 4096);
                ++looked;
                if (first) {
                    pages[page] = now;
                } else if (const auto it = pages.find(page); it == pages.end() || it->second != now) {
                    if (++other <= 60) std::printf("beginning: %#llx is other %s\n", page, when);
                }
            }
        }
        std::printf("beginning: %llu pages looked at %s, %llu other than at the careful run's\n", looked, when, other);
    }
};
Beginning g_beginning;

/// A page that is right already is not touched: to the renderer each touch is a write of the game's.
#include "ryty_gpu/tools/replay_flight.inl"

bool LayPage(const Guest& guest, u64 page, const void* bytes, u64 size) {
    const bool image = page >= kImage && page + size <= kImage + kImageSize;
    if (!image && guest.hash(page, size) == XXH3_64bits(bytes, size)) return false;
    Put(page, bytes, size);
    return true;
}

Versions g_versions; ///< of LayChanges

/// Pages that lie wholly in pictures the card had drawn when the series began. What changes there is the renderer writing them back to the
/// game's memory: laid as if it were the game's, it would be read into the picture again, over what this run has drawn.
const std::set<u64>& DrawnPages(const std::filesystem::path& folder) {
    static const std::set<u64> pages = [&] {
        std::set<u64> drawn;
        std::ifstream card{folder / "card-memory.bin", std::ios::binary};
        for (RytyReplay::CardMemory head; card.read(reinterpret_cast<char*>(&head), sizeof(head)); card.seekg(std::streamoff(head.bytes), std::ios::cur)) {
            if (head.kind != RytyReplay::Drawn) continue;
            for (u64 at = (head.address + 4095) & ~u64{4095}; at + 4096 <= head.address + head.bytes; at += 4096) drawn.insert(at);
        }
        return drawn;
    }();
    return pages;
}

/// What lies in a picture the card has drawn is the card's: a recording has its results as if the game had written them. Laid so, before a
/// job or behind a picture, such a word made the renderer read the picture from memory again: half of it one of the glow's sizes, half of
/// it another, and blocks and rings of colour in the picture. RYTY_REPLAY_DRAWN=0: they are laid, as before.
struct Drawn {
    std::vector<u64> ranges = std::vector<u64>(2 * 8192); ///< begin, end; sorted
    u32 count = 0;
    u64 left = 0, jobs = 0; ///< words; those of jobs' results
    void Look(const Guest& guest) {
        static const bool leave = [] { const char* const env = std::getenv("RYTY_REPLAY_DRAWN"); return !env || *env != '0'; }();
        if (leave) count = guest.drawn(ranges.data(), u32(ranges.size() / 2));
    }
    bool Holds(u64 address) const {
        u32 low = 0, high = count; // the first that begins behind it
        while (low < high) {
            const u32 middle = (low + high) / 2;
            if (ranges[middle * 2] <= address) low = middle + 1;
            else high = middle;
        }
        return low != 0 && address < ranges[(low - 1) * 2 + 1];
    }
    bool Meets(u64 page) const {
        u32 low = 0, high = count;
        while (low < high) {
            const u32 middle = (low + high) / 2;
            if (ranges[middle * 2] < page + 4096) low = middle + 1;
            else high = middle;
        }
        return low != 0 && page < ranges[(low - 1) * 2 + 1];
    }
};
Drawn g_drawn;

/// What the game had last been seen to have in the pages noted in this picture, and which of those the card writes, too.
struct Noted {
    std::map<u64, std::array<u32, 1024>> pages;
    std::set<u64> cards;
};

/// What the game's memory had other at the end of picture `number` than at the end of the one before. `end` false: before it is played,
/// what no submission of it can have seen before: pages nobody looked at. true: after it, the others: those written in between, and those
/// that were looked at before each submission and had not changed at any (`later` gets them). There the game had already written for the
/// next picture. Laid before, the sky of a race was drawn with what was to come.
void LayChanges(const Guest& guest, const std::filesystem::path& folder, u32 number, const std::vector<Mapped>& mapped, const std::set<u64>& written, std::set<u64>& later,
                bool end, const Noted& noted) {
    static std::array<std::ifstream, kFiles> files;
    std::ifstream index{folder / ChangesName(number)};
    if (!index) Fail("no " + ChangesName(number));
    constexpr u64 kPage = 4096;
    const std::vector<Mapped> looked = end ? std::vector<Mapped>{} : ReadLooked(folder, number);
    auto& versions = g_versions;
    if (versions.pages.empty()) {
        versions.Read(folder / "memory.idx");
        for (u32 before_it = 1; before_it <= StartOf(folder); ++before_it) versions.Read(folder / ChangesName(before_it));
    }
    const auto open = [&](u64 of) -> std::ifstream& {
        auto& file = files[of % kFiles];
        if (!file.is_open()) file.open(folder / ("memory-" + std::to_string(of) + ".bin"), std::ios::binary);
        return file;
    };
    u64 laid = 0, same = 0, no_place = 0;
    std::vector<char> bytes;
    std::string kind;
    std::array<u32, 1024> before;
    while (index >> kind >> std::hex) {
        u64 to = 0, size = 0, from = 0, of = 0;
        index >> to >> size >> from >> of;
        if (kind != "d") continue;
        auto& file = open(of);
        bytes.resize(size);
        if (!file.seekg(std::streamoff(from)) || !file.read(bytes.data(), std::streamsize(size))) Fail("the memory's files end early");
        const bool image = to >= kImage && to + size <= kImage + kImageSize;
        if (!image && !IsMapped(mapped, to, size)) {
            no_place += size;
            continue;
        }
        for (u64 page = 0; page < size; page += kPage) {
            const u64 part = std::min(kPage, size - page);
            const u64 at = to + page;
            if (!end && !written.contains(at) && IsMapped(looked, at, 4096)) later.insert(at);
            // RYTY_REPLAY_AFTER=1: textures GT7 loads while it drives (0x3000000000 and up) come after the picture they were loaded in.
            static const bool after = std::getenv("RYTY_REPLAY_AFTER") != nullptr;
            if (after && !end && at >= 0x3000000000 && at < 0x3100000000) later.insert(at);
            if ((later.contains(at) || written.contains(at)) != end) continue;
            if (!written.contains(at) && DrawnPages(folder).contains(at)) continue;
            if (part == kPage) {
                // Only the words that are other than they were: the rest of the page may be the card's, newer than what the files have.
                before.fill(0);
                if (const auto was = versions.pages.find(at); was != versions.pages.end()) {
                    auto& old = open(was->second.second);
                    if (!old.seekg(std::streamoff(was->second.first)) || !old.read(reinterpret_cast<char*>(before.data()), kPage)) Fail("the memory's files end early");
                }
                auto* const now = reinterpret_cast<u32*>(bytes.data() + page);
                for (u32 word = 0; word < 1024; ++word) {
                    if (now[word] == before[word] || g_drawn.Holds(at + word * 4) || (end && guest.card_wrote(at) && guest.card_wrote_now(at + word * 4))) now[word] = Word(at + word * 4);
                }
            }
            (LayPage(guest, to + page, bytes.data() + page, part) ? laid : same) += part;
        }
    }
    if (!end) std::printf("picture %u: %zu pages are for later; %.1f MB of the memory laid, %.1f MB were right already, %.1f MB have no place\n", number, later.size(), double(laid) / (1 << 20),
                double(same) / (1 << 20), double(no_place) / (1 << 20));
    if (!end) return;
    versions.Read(folder / ChangesName(number));
    // A word that was changed and changed back since the last submission is in no list: what was laid for a submission would stay.
    for (const auto& [at, last] : noted.pages) {
        before.fill(0);
        if (const auto is = versions.pages.find(at); is != versions.pages.end()) {
            auto& file = open(is->second.second);
            if (!file.seekg(std::streamoff(is->second.first)) || !file.read(reinterpret_cast<char*>(before.data()), kPage)) Fail("the memory's files end early");
        }
        const bool cards = noted.cards.contains(at);
        for (u32 word = 0; word < 1024; ++word) {
            const u32 here = Word(at + word * 4);
            if (here != before[word] && (!cards || here == last[word]) && !g_drawn.Holds(at + word * 4)) Put(at + word * 4, before[word]);
        }
    }
    // Now it has to be the game's, but for what only this run's card has made.
    static const bool tell = std::getenv("RYTY_REPLAY_MEMORY") != nullptr;
    if (!tell) return;
    std::map<u64, std::pair<u32, u32>> other; ///< by 64 KB: pages, words
    for (const u64 at : versions.touched) {
        const auto place = versions.pages.at(at);
        if (!IsMapped(mapped, at, 4096)) continue;
        auto& file = open(place.second);
        if (!file.seekg(std::streamoff(place.first)) || !file.read(reinterpret_cast<char*>(before.data()), kPage)) Fail("the memory's files end early");
        if (std::memcmp(before.data(), reinterpret_cast<const void*>(at), kPage) == 0) continue;
        u32 words = 0;
        for (u32 word = 0; word < 1024; ++word) words += before[word] != Word(at + word * 4);
        auto& of = other[at >> 16];
        ++of.first, of.second += words;
    }
    std::printf("memory after picture %u:", number);
    for (const auto& [at, of] : other) std::printf(" %llx:%u/%u", at << 16, of.first, of.second);
    std::printf("\n");
}

/// --heap: whether anything has written over the heap since the last look.
void LookAtHeap(const Options& options, u32 loop, const char* after) {
    if (!options.heap) return;
    std::array<HANDLE, 64> heaps{};
    const DWORD count = std::min<DWORD>(GetProcessHeaps(DWORD(heaps.size()), heaps.data()), DWORD(heaps.size()));
    for (DWORD i = 0; i < count; ++i) {
        if (HeapValidate(heaps[i], 0, nullptr)) continue;
        std::printf("THE HEAP IS WRITTEN OVER: number %lu of %lu, loop %u, after %s\n", i, count, loop, after);
        End(Failed);
    }
}

int Play(const Options& options) {
    using RytyReplay::Kind;
    std::setvbuf(stdout, nullptr, _IONBF, 0); // what was said last is wanted when the card is lost
    const Guest guest = Start(options); // first: a journal is large, and would lie where the game's program has to
    u32 pictures = 1; ///< the first is played `loops` times, the others of a series once each
    const u32 start = options.pictures > 1 ? StartOf(options.recording) : 0;
    if (start != 0 && options.loops != 0) Fail("this series starts after its picture " + std::to_string(start) + ": --loops 0");
    while (pictures < options.pictures && std::filesystem::exists(PictureFile(options.recording, start + pictures))) ++pictures;
    const u32 loops = options.loops + pictures - 1;
    auto scene = std::make_unique<Scene>(ReadPicture(options.recording, start));
    // Pages with the game's commands, rings and labels: nothing of the card's is laid there.
    std::set<u64> game_pages;
    const auto keep_pages = [&](u64 begin, u64 bytes) { for (u64 page = begin >> 12; bytes && page <= (begin + bytes - 1) >> 12; ++page) game_pages.insert(page); };
    for (const auto& [event, body] : scene->recorded.events) {
        if (Kind(event.kind) == Kind::CommandBuffer) {
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            if ((commands.flags & RytyReplay::NotTheGames) == 0) keep_pages(commands.address, u64{commands.words} * 4);
        } else if (Kind(event.kind) == Kind::Label) {
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            keep_pages(label.address, std::max(label.bytes, 4u));
        } else if (Kind(event.kind) == Kind::Queue) {
            const auto queue = Recorded::As<RytyReplay::QueueState>(body);
            keep_pages(queue.ring, u64{queue.ring_words} * 4), keep_pages(queue.read_pointer, 4);
        }
    }
    const auto mapped = LoadMemory(guest, options, game_pages);

    // Memory as it was before the picture: labels from the last write to the first. (Some lie inside command buffers.)
    // `known`: what was looked at before each submission of a series' picture. There the memory is as the picture before left it, which is
    // what this one begins with: GT7 uses the words of a job's constants for labels later in the same picture, and with those put back the
    // sky's table was made of zeros (a blue sky, glaring mirrors, then a dark cockpit).
    const auto labels_back = [&](const std::vector<Mapped>& known) {
        for (const auto& [event, body] : std::views::reverse(scene->recorded.events)) {
            if (Kind(event.kind) != Kind::Label) continue;
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            if (IsMapped(known, label.address, std::max(label.before_bytes, 4u))) continue;
            if (label.before_bytes) Put(label.address, body + sizeof(label) + label.bytes, label.before_bytes);
        }
    };

    // What was decoded has to be there.
    const auto look_at_commands = [&] {
        u32 compared = 0, changed = 0, foreign = 0;
        std::vector<u64> rewinds;
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) == Kind::Rewind) rewinds.push_back(Recorded::As<RytyReplay::Commands>(body).address);
            if (Kind(event.kind) == Kind::Wait) foreign += Recorded::As<RytyReplay::WaitPacket>(body).memory == 2;
        }
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) != Kind::CommandBuffer) continue;
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            const u64 end = commands.address + u64{commands.words} * 4;
            if ((commands.flags & (RytyReplay::NotTheGames | RytyReplay::Held)) != 0 || commands.words == 0) continue;
            if (std::ranges::any_of(rewinds, [&](u64 at) { return at >= commands.address && at < end; })) continue;
            ++compared;
            if (guest.hash(commands.address, end - commands.address) != commands.hash && ++changed <= 5) {
                std::printf("changed after it was decoded: commands at %#llx, %u words\n", commands.address, commands.words);
            }
        }
        std::printf("%u of %u command buffers are not as they were decoded; %u waits for flips' labels\n", changed, compared, foreign);
        // A flip's label lies in the renderer's own memory, elsewhere in each run: the packet is told where it is in this one.
        const u64 labels_then = scene->flip_labels;
        u64 labels_now = 0;
        guest.labels(guest.handle, &labels_now);
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) != Kind::Wait) continue;
            const auto wait = Recorded::As<RytyReplay::WaitPacket>(body);
            if (wait.memory != 2) continue;
            if (wait.address < labels_then || wait.address >= labels_then + 16 * 8 || !guest.set_state) Fail("a queue waits for a word that is neither the game's nor a flip's");
            const u64 address = labels_now + (wait.address - labels_then);
            const u32 low = u32(address) | (Word(wait.packet + 8) & 3);
            Put(wait.packet + 8, low), Put(wait.packet + 12, u32(address >> 32));
            g_flip_words.Set(wait.packet + 8, u32(wait.address) | (low & 3), low), g_flip_words.Set(wait.packet + 12, u32(wait.address >> 32), u32(address >> 32));
            // And in what is written there before a submission.
            for (const auto& [other, bytes] : scene->recorded.events) {
                if (Kind(other.kind) != Kind::Memory) continue;
                const auto write = Recorded::As<RytyReplay::MemoryWrite>(bytes);
                const auto put = [&](u64 at, u32 value, u32 kept) {
                    if (at < write.address || at + 4 > write.address + write.bytes) return;
                    auto* const to = const_cast<std::uint8_t*>(bytes) + sizeof(write) + (at - write.address);
                    u32 old = 0;
                    std::memcpy(&old, to, 4);
                    value |= old & kept;
                    std::memcpy(to, &value, 4);
                };
                put(wait.packet + 8, u32(address), 3), put(wait.packet + 12, u32(address >> 32), 0);
            }
        }
    };
    // The memory is as the first picture left it, the card's pictures, too: with --loops 0 a series goes on from there, as the game did.
    const bool goes_on = options.loops == 0;
    if (goes_on && pictures < 2) Fail("--loops 0 is for a series");
    if (!goes_on) labels_back({}), look_at_commands();

    // The state the picture begins with.
    for (const auto& [group, slots] : scene->groups) {
        for (size_t first = 0; first < slots.size();) {
            size_t count = 1;
            while (first + count < slots.size() && slots[first + count].slot == slots[first].slot + s32(count)) ++count;
            std::vector<void*> addresses;
            for (size_t i = 0; i < count; ++i) addresses.push_back(reinterpret_cast<void*>(slots[first + i].address));
            BufferAttribute attribute;
            std::memcpy(&attribute, slots[first].attribute, sizeof(attribute));
            if (guest.register_buffers(guest.handle, slots[first].slot, addresses.data(), s32(count), &attribute) < 0) Fail("the display's buffers");
            first += count;
        }
    }
    // The queues have to get their own numbers, so the free ones between them are taken and given back.
    std::vector<int> fillers;
    for (const auto& [state, number] : scene->queues) {
        const u32 value = Word(state.read_pointer);
        int got = 0;
        while ((got = guest.map_queue(state.pipe, 0, state.ring, state.ring_words, reinterpret_cast<u32*>(state.read_pointer))) != int(number)) {
            if (got <= 0 || got > int(number)) Fail("compute queue " + std::to_string(number) + " cannot get its number");
            fillers.push_back(got);
        }
        Word(state.read_pointer) = value;
    }
    for (const int filler : fillers) guest.unmap_queue(u32(filler));
    const auto set = [&](const RytyReplay::SignalState& now) {
        const auto has = [&](u32 bit) { return int((now.bits & bit) != 0); };
        guest.set_state(has(RytyReplay::InRace), has(RytyReplay::RaceRunning), has(RytyReplay::OnTrack), has(RytyReplay::Ahead));
    };
    set(scene->signals);
    const auto next = goes_on ? std::make_unique<Scene>(ReadPicture(options.recording, start + 1)) : nullptr;
    for (const auto& [event, body] : (next ? next : scene)->recorded.events) {
        if (Kind(event.kind) == Kind::Registers && guest.set_registers(body, event.bytes) != 0) Fail("the recording is of another build of the renderer");
    }
    const auto pictures_back = [&] {
        if (std::ifstream file{options.recording / "card-pictures.bin", std::ios::binary}; goes_on && file) {
            u32 levels = 0, left_out = 0;
            std::vector<std::uint8_t> info, bytes;
            for (RytyReplay::CardPicture head; file.read(reinterpret_cast<char*>(&head), sizeof(head)); ++levels) {
                info.resize(head.info_bytes), bytes.resize(head.picture.bytes);
                if (!file.read(reinterpret_cast<char*>(info.data()), std::streamsize(info.size())) || !file.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size()))) Fail("card-pictures.bin ends early");
                static const bool tell = std::getenv("RYTY_REPLAY_TELL") != nullptr;
            if (tell) std::printf("putting back %s, version %llu%s\n", RytyReplay::PictureName(head.picture).c_str(), head.version, head.from_cpu ? ", a texture" : "");
            const int made = guest.restore(&head, info.data(), bytes.data());
                if (made == 2) Fail("the card's pictures are of another build of the renderer");
                if (made != 0 && ++left_out <= 10) std::printf("not put back: %s\n", RytyReplay::PictureName(head.picture).c_str());
            }
            std::printf("the card's pictures: %u levels put back, %u not\n", levels - left_out, left_out);
        }
    };
    pictures_back();
    std::printf("%zu compute queues, %zu display groups, signals %#x, %u pictures a second at most\n", scene->queues.size(), scene->groups.size(), scene->signals.bits, scene->signals.refreshes);

    u64 not_seen = 0;
    std::unordered_map<u64, u64> settled; ///< in this loop, by page: labels before this event have come and are written over
    std::set<u64> came; ///< in this loop: what is written over them later is not a sign that they are missing
    const auto labels_came = [&](u64 before, u64 begin, u64 end) {
        std::map<u64, const LabelCame*> last; ///< of several at one place the last one stays
        for (const LabelCame& label : scene->labels) {
            if (label.number >= before || label.address >= end || begin >= label.address + label.bytes) continue;
            if (const auto it = settled.find(label.address >> 12); it != settled.end() && label.number < it->second) continue;
            last[label.address] = &label;
        }
        for (const auto& [address, label] : last) {
            if (!came.insert(label->number).second) continue;
            if (!label->tells) {
                ++not_seen;
                continue;
            }
            const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{options.limit_ms};
            while (std::memcmp(reinterpret_cast<const void*>(g_blocks.There(address, label->number)), label->value, label->bytes) != 0) {
                if (std::chrono::steady_clock::now() > limit) {
                    std::printf("a label at %#llx does not come before its memory is written over\n", address);
                    End(Hangs);
                }
                YieldProcessor();
            }
        }
    };
    std::map<std::pair<u32, u64>, size_t> used;
    std::vector<HeldWords> read; ///< in this loop
    u64 waited_for = 0;
    // In the order they are decoded: a buffer, then what it calls, which has its own.
    const auto give_words = [&](auto&& self, u64 number_now, u32 queue, const u32* words, u32 count) -> void {
        for (u32 at = 0; at < count;) {
            const u32 header = words[at], kind = header >> 30;
            const u32 size = kind == 3 ? ((header >> 16 & 0x3fff) + 2) : kind == 0 ? ((header >> 16 & 0x3fff) + 2) : 1;
            if (kind == 3 && (header >> 8 & 0xff) == 0x3f && at + 3 < count) {
                const u64 address = words[at + 1] | u64{words[at + 2] & 0xffff} << 32;
                const auto it = scene->held.find({queue, address});
                size_t& number = used[{queue, address}];
                if (it != scene->held.end() && number < it->second.size()) {
                    const HeldWords& now = it->second[number++];
                    auto* const to = reinterpret_cast<void*>(address);
                    if (std::memcmp(to, now.data, u64{now.words} * 4) != 0) {
                        for (const HeldWords& before : read) {
                            if (before.address >= address + u64{now.words} * 4 || address >= before.address + u64{before.words} * 4) continue;
                            const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{options.limit_ms};
                            while (!guest.queue_idle(before.queue)) {
                                if (std::chrono::steady_clock::now() > limit) Fail("queue " + std::to_string(before.queue) + " does not finish with commands that are written over");
                                YieldProcessor();
                                ++waited_for;
                            }
                        }
                        labels_came(number_now, address & ~u64{4095}, (address + u64{now.words} * 4 + 4095) & ~u64{4095});
                        Put(address, now.data, u64{now.words} * 4);
                    }
                    read.push_back(now);
                    self(self, number_now, queue, reinterpret_cast<const u32*>(now.data), now.words);
                }
            }
            at += size;
        }
    };

    // Where something hangs: the waits met before an event that no word in memory answers now.
    const auto tell_waits = [&](u64 before) {
        u32 told = 0;
        for (const auto& [event, body] : scene->recorded.events) {
            if (Kind(event.kind) != Kind::Wait || event.number >= before || (event.queue != 0 && guest.queue_idle(event.queue))) continue;
            const auto wait = Recorded::As<RytyReplay::WaitPacket>(body);
            if (wait.memory != 1 || RytyReplay::Answers(wait, Word(wait.address)) || ++told > 16) continue;
            std::printf("  event %llu, queue %u waits for %#llx: function %u, reference %#x, mask %#x, there %#x, in the game %#x; the packet at %#llx is %s\n",
                        event.number, event.queue, wait.address, wait.function, wait.reference, wait.mask, Word(wait.address), wait.seen, wait.packet,
                        Word(wait.packet + 16) == wait.reference ? "there" : "written over");
        }
        for (const auto& [state, number] : scene->queues) {
            if (!guest.queue_idle(number)) std::printf("  queue %u is not through\n", number);
        }
        for (const auto& [event, body] : scene->recorded.events) { // what a queue that stands has been given other than the game had it
            if (Kind(event.kind) != Kind::CommandBuffer || event.number + 200 < before || event.number >= before || event.queue == 0 || guest.queue_idle(event.queue)) continue;
            const auto commands = Recorded::As<RytyReplay::Commands>(body);
            if (event.bytes < sizeof(commands) + u64{commands.words} * 4) continue;
            for (u32 word = 0, shown = 0; word < commands.words && shown < 12; ++word) {
                u32 theirs;
                std::memcpy(&theirs, body + sizeof(commands) + word * 4, 4);
                if (Word(commands.address + word * 4) != theirs) std::printf("  commands at %#llx, word %u: %#x, in the game %#x\n", commands.address, word, Word(commands.address + word * 4), theirs), ++shown;
            }
        }
    };

    // What the game wrote for a submission, just before it. Work of the same queue may still have to read what lies there.
    std::vector<std::pair<const std::uint8_t*, bool>> writes; ///< and whether the card writes there, too
    std::set<u32> busy; ///< queues that got work in this loop
    u64 pages_written = 0, pages_waited = 0, late = 0, times_behind = 0, times_card = 0;
    u32 loop_now = 0;
    alignas(64) std::array<u32, 1024> wanted;
    Noted noted; ///< pages of `written` as the game's memory had them last
    // How far each queue had come in the game by now: by that it knew what it may write over. Not less here, then. (What was decoded is
    // recorded, too: the recorder reads the arguments.)
    std::array<u64, 64> decoded{};
    const auto catch_up = [&](u64 number_now) {
        bool behind = false;
        const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{options.limit_ms};
        auto push = std::chrono::steady_clock::now() + std::chrono::milliseconds{5};
        for (u32 of = 0; of < decoded.size(); ++of) {
            while (guest.progress(of) < decoded[of]) {
                behind = true;
                if (const auto now = std::chrono::steady_clock::now(); now > push) { // a label may hang on work that is recorded and not handed in
                    guest.hand_in();
                    push = now + std::chrono::milliseconds{5};
                }
                if (std::chrono::steady_clock::now() > limit) {
                    std::printf("loop %u, before event %llu: queue %u is at %llu, in the game it was at %llu\n", loop_now, number_now, of, guest.progress(of), decoded[of]); TellThreads();
                    tell_waits(number_now);
                    End(Hangs);
                }
                YieldProcessor();
            }
        }
        times_behind += behind;
        guest.recorded();
    };
    const auto write_memory = [&](u64 number_now, u32 queue) {
        if (!writes.empty()) catch_up(number_now);
        bool waited = !busy.contains(queue);
        // The game writes over memory once the card is through with it. When that was is not in the recording, and much of it is read where
        // it lies: so all that was handed in by then is done first.
        bool card_done = !writes.empty() && !options.loose;
        if (card_done) guest.card_done(), ++times_card;
        for (const auto& [body, cards] : writes) {
            const auto write = Recorded::As<RytyReplay::MemoryWrite>(body);
            for (u64 page = 0; page < write.bytes; page += 4096) {
                const u64 at = write.address + page;
                const auto* const bytes = body + sizeof(write) + page;
                // Only what the game itself has written since it was last looked at. (This run may be ahead of the game: what differs from the
                // memory here can be its own card's.)
                auto& known = noted.pages[at];
                if (cards) noted.cards.insert(at);
                const auto before = known;
                std::memcpy(wanted.data(), bytes, sizeof(wanted));
                std::bitset<1024> changed;
                for (u32 word = 0; word < 1024; ++word) changed[word] = wanted[word] != known[word];
                known = wanted;
                std::bitset<1024> labels_words; ///< of any label of this picture
                // Labels lie in the same pages.
                if (const auto labels_here = scene->labels_in.find(at >> 12); labels_here != scene->labels_in.end()) {
                    std::map<u64, std::pair<const LabelCame*, const LabelCame*>> around; ///< the last before now, the first after
                    for (const u32 number : labels_here->second) {
                        const LabelCame& label = scene->labels[number];
                        for (u64 of = label.address; of < label.address + label.bytes && of < at + 4096; of += 4) labels_words.set((of - at) / 4);
                        auto& [last, next] = around[label.address];
                        if (label.number < number_now) {
                            last = &label;
                        } else if (!next) {
                            next = &label;
                        }
                    }
                    for (const auto& [address, labels_there] : around) {
                        const auto [last, next] = labels_there;
                        // One that has come is the game's memory again. (One that does not change its word cannot be seen to come.)
                        if (!last || !last->tells || came.contains(last->number)) continue;
                        const u32 size = u32(std::min<u64>(last->bytes, at + 4096 - address)), word = u32(address - at) / 4;
                        const auto* const captured = reinterpret_cast<const std::uint8_t*>(wanted.data()) + (address - at);
                        const auto* const there = reinterpret_cast<const void*>(g_blocks.There(address, last->number));
                        const auto set = [&](bool to) { for (u32 one = 0; one < (size + 3) / 4 && word + one < 1024; ++one) changed[word + one] = to; };
                        const bool is_label = std::memcmp(captured, last->value, size) == 0;
                        const bool moved = changed[word] || (size > 4 && word + 1 < 1024 && changed[word + 1]);
                        // Come in the game, by which it knew that the page is free; and perhaps written over since. So it comes here first.
                        const bool had_come = is_label || moved;
                        // Not to be told from "not yet": come, and put back for the next use within one look.
                        const bool maybe = !had_come && next && next->before_bytes >= size && std::memcmp(captured, next->before, size) == 0;
                        if (!had_come && !maybe) continue;
                        const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{had_come ? options.limit_ms : 50};
                        bool here = false, past = false;
                        // A count that has gone on meanwhile has come, too: this run may be further than the game was.
                        const auto gone_on = [&] {
                            return std::ranges::any_of(labels_here->second, [&](u32 number) {
                                const LabelCame& later = scene->labels[number];
                                return later.address == address && later.number > last->number && later.bytes >= size && std::memcmp(later.value, last->value, size) != 0 &&
                                       std::memcmp(reinterpret_cast<const void*>(g_blocks.There(address, later.number)), later.value, size) == 0;
                            });
                        };
                        while (!(here = std::memcmp(there, last->value, size) == 0) && !(past = gone_on()) && std::chrono::steady_clock::now() < limit) YieldProcessor();
                        if (past) {
                            came.insert(last->number);
                            set(false); // what is there is newer than what the game had
                            continue;
                        }
                        if (!here && had_come) {
                            std::printf("loop %u, before event %llu (queue %u): the label at %#llx of event %llu had come in the game and does not here: %#x\n", loop_now,
                                        number_now, queue, address, last->number, Word(address));
                            tell_waits(number_now);
                            End(Hangs);
                        }
                        if (here) came.insert(last->number);
                        if (here && there != reinterpret_cast<const void*>(address)) Put(address, last->value, size & ~3u); // where the game has it
                        late += maybe && !here;
                        set(here && !is_label);
                    }
                }
                if (!cards) { // what is not a label's word is the game's alone: it has to be right whether it has just changed or not
                    for (u32 word = 0; word < 1024; ++word) {
                        if (!labels_words.test(word)) changed[word] = wanted[word] != Word(at + word * 4);
                    }
                }
                if (g_drawn.Meets(at)) {
                    for (u32 word = 0; word < 1024; ++word) {
                        if (changed[word] && g_drawn.Holds(at + word * 4)) changed.reset(word), ++g_drawn.left;
                    }
                }
                // And what a job of this picture has worked out in the memory for its data: no two pictures share that, and the game's processor has
                // no part in it. A flight waited for the job, 4 ms a picture, to write what the job had written. RYTY_REPLAY_JOBS=0: as before.
                static const bool leave_jobs = [] { const char* const env = std::getenv("RYTY_REPLAY_JOBS"); return !env || *env != '0'; }();
                if (leave_jobs && cards && g_tape.on && at >= kFrameMemory && at < kFrameMemoryEnd) {
                    for (u32 word = 0; word < 1024; ++word) {
                        if (changed[word] && guest.card_wrote_lately(at + word * 4)) changed.reset(word), ++g_drawn.jobs;
                    }
                }
                if (changed.none()) continue;
                if (!waited) {
                    // Work of this queue may stand until something else comes that is still to be handed in: not for long, then.
                    const auto limit = std::chrono::steady_clock::now() + std::chrono::milliseconds{100};
                    while (!guest.queue_idle(queue) && std::chrono::steady_clock::now() < limit) YieldProcessor();
                    guest.recorded();
                    waited = true, ++pages_waited;
                }
                if (cards) {
                    // A change here may be the game's card's; then this run's card makes it, too, or has made more of it by now. What is
                    // still as it was once the card is through with all work so far was the CPU's.
                    const auto as_before = [&] {
                        for (u32 word = 0; word < 1024; ++word) {
                            if (changed[word] && Word(at + word * 4) != wanted[word] && Word(at + word * 4) == before[word]) return true;
                        }
                        return false;
                    };
                    if (!card_done && as_before()) guest.card_done(), card_done = true, ++times_card;
                    g_tape.from = 2;
                    for (u32 word = 0; word < 1024; ++word) {
                        static const bool again = std::getenv("RYTY_REPLAY_AGAIN") != nullptr; // (a job that goes on from it would do so twice)
                        if (again && changed[word] && Word(at + word * 4) == wanted[word]) PutAgain(at + word * 4, wanted[word]);
                        changed[word] = changed[word] && Word(at + word * 4) == before[word];
                    }
                }
                g_tape.from = cards ? 2 : 1;
                for (u32 word = 0; word < 1024; ++word) { // word by word: the card may write a label into this page at this moment
                    if (changed[word] && Word(at + word * 4) != wanted[word]) Put(at + word * 4, wanted[word]);
                }
                g_tape.from = 0;
                settled[at >> 12] = number_now;
                ++pages_written;
            }
        }
        writes.clear();
        busy.insert(queue);
    };

    const auto tape_signals = [&](const RytyReplay::SignalState& now) {
        if (g_tape.on) g_tape.steps.push_back({.what = Tape::Do::Signals, .at = g_tape.Keep(&now, sizeof(now) / 4), .count = 1});
        set(now);
    };
    std::ofstream result{options.result};
    if (!result) Fail("cannot write " + options.result.string());
    Say("playing");
    struct {
        u64 address = 0, size = 0;
        u32 kind = 0, first = 0, last = 0;
    } disturb;
    if (!options.disturb.empty()) std::swscanf(options.disturb.c_str(), L"%llx,%llx,%u,%u,%u", &disturb.address, &disturb.size, &disturb.kind, &disturb.first, &disturb.last);
    std::vector<double> times;
    u32 rings_moved = 0; ///< (--flight) queues that did not go on where they were
    const u32 warm = goes_on ? std::min(options.warm, loops) : 0;
    if (options.flight && warm == 0) Fail("--flight is for a series that is warmed up");
    if (options.flight) {
        s64 place = -1;
        void* at = reinterpret_cast<void*>(Blocks::kAt);
        if (IsMapped(mapped, Blocks::kAt, 4096)) Fail("the game has memory where the jobs' copies would lie");
        if (guest.allocate(0, s64{64} << 30, Blocks::kSize, 64 << 10, 3, &place) != 0 || guest.map(&at, Blocks::kSize, 0x33, 0x10, place, 0) != 0 || at != reinterpret_cast<void*>(Blocks::kAt)) Fail("no memory for the jobs' copies");
        // The pages of the heap that go from job to job: other each time they are looked at, so many times a picture (RYTY_REPLAY_HEAP, 0: only the
        // blocks known by their address). With all that change twice a job's copy had 21 pages, and they took the player longer than the waits had.
        static const u32 heap = [] { const char* const env = std::getenv("RYTY_REPLAY_HEAP"); return env ? u32(std::atoi(env)) : 0u; }();
        std::map<u64, u32> times;
        constexpr u32 kLookAt = 6;
        for (u32 number = 0; heap != 0 && number < kLookAt; ++number) {
            const auto one = ReadPicture(options.recording, start + 1 + number);
            std::unordered_map<u64, u64> before;
            for (const auto& [event, body] : one.events) {
                if (Kind(event.kind) != Kind::Memory) continue;
                const auto write = Recorded::As<RytyReplay::MemoryWrite>(body);
                for (u64 page = 0; page < write.bytes; page += 4096) {
                    const u64 at = write.address + page;
                    if (at < kJobHeap || at >= kJobHeapEnd) continue;
                    const u64 hash = XXH3_64bits(body + sizeof(write) + page, 4096);
                    const auto [its, fresh] = before.try_emplace(at, hash);
                    if (!fresh && std::exchange(its->second, hash) != hash) ++times[at];
                }
            }
        }
        std::erase_if(times, [](const auto& page) { return page.second < heap * kLookAt; });
        for (const auto& [page, count] : times) std::printf("goes from job to job: %#llx, %.1f times a picture\n", page, double(count) / kLookAt);
        Blocks::Learn(times);
        std::printf("%zu pages of the job heap go from job to job; a copy has %llu KB\n", times.size(), Blocks::each >> 10);
        g_blocks.on = true, g_blocks.mapped = &mapped;
    }
    const auto begin_anew = [&] {
        for (const auto& [begin, end] : mapped) guest.forget(begin, end - begin);
        if (g_blocks.on) { // the tape has only what changes
            guest.forget(Blocks::kAt, Blocks::kSize);
            std::memset(reinterpret_cast<void*>(Blocks::kAt), 0, std::min(Blocks::kSize, u64{g_blocks.jobs} * Blocks::each));
            g_blocks.jobs = 0, g_blocks.entered.clear(), g_blocks.entered_in.clear(), g_blocks.lows.clear(), g_blocks.points_to.clear(), g_blocks.entries.clear();
        }
        LayMemory(options, mapped, game_pages, true);
        g_versions = {};
        for (const auto& [event, body] : next->recorded.events) {
            if (Kind(event.kind) == Kind::Registers) guest.set_registers(body, event.bytes);
        }
        pictures_back();
    };
    std::map<u32, std::deque<std::pair<u32, u32>>> in_ring; ///< (--flight) by queue: submissions and their words
    std::vector<Queue> first_queues; ///< (--flight) of the first picture on the tape
    for (u32 turn = 0; turn < loops + warm; ++turn) {
        const bool warming = turn < warm;
        const u32 loop = warming ? turn : turn - warm;
        if (turn == warm && warm != 0) {
            begin_anew();
            Say("all begins anew");
            g_beginning.Look(mapped, "at the careful run's beginning");
            if (goes_on) guest.labels_anew(), guest.note(1);
            if (options.flight) {
                g_tape.on = true, g_tape_guest = &guest, in_ring.clear();
                g_tape.steps.reserve(size_t{pictures} * 400000), g_tape.words.reserve(size_t{pictures} * 6000000); // (or they lie there twice while they grow)
                for (const auto& [state, number] : scene->queues) g_tape.rings.emplace_back(state.ring, state.ring + u64{state.ring_words} * 4);
                TapeSubmission(guest);
                g_tape.through.clear(); // (nothing is before the first)
            }
        }
        if (loop >= options.loops) {
            const u32 number = start + loop - options.loops + 1;
            g_tape.from = 3;
            if (number > start + 1) LayChanges(guest, options.recording, number - 1, mapped, scene->written, scene->later, true, noted);
            scene.reset(); // (not two of them)
            scene = std::make_unique<Scene>(ReadPicture(options.recording, number));
            g_tape.from = 4;
            LayChanges(guest, options.recording, number, mapped, scene->written, scene->later, false, noted);
            g_tape.from = 0;
            LookAtHeap(options, loop, "the changes were laid");
            labels_back(ReadLooked(options.recording, number));
            look_at_commands();
            tape_signals(scene->signals);
        } else {
            labels_back({});
        }
        for (const auto& [state, number] : scene->queues) {
            if (g_tape.on && loop == options.loops) first_queues.push_back({state, number});
            if (g_tape.on && loop > options.loops && Word(state.read_pointer) != state.read_value) ++rings_moved;
            Word(state.read_pointer) = state.read_value;
            guest.set_queue(number, state.next);
        }
        LookAtHeap(options, loop, "the labels were put back");
        noted.pages.clear(), noted.cards.clear();
        guest.next_picture(), g_drawn.Look(guest);
        for (const u64 page : scene->written) std::memcpy(noted.pages[page].data(), reinterpret_cast<const void*>(page), 4096);
        loop_now = loop;
        used.clear(), read.clear(), came.clear(), writes.clear(), busy.clear(), settled.clear();
        decoded.fill(0);
        guest.reset_progress();
        if (options.ask && !warming && loop + 1 + std::max(options.series, 1u) == loops && guest.ask(std::max(options.series, 1u)) == 0) Fail("nothing will be recorded");
        const auto from = std::chrono::steady_clock::now();
        std::thread disturbing;
        if (disturb.kind >= 3 && loop == disturb.first) {
            guest.disturb(disturb.address, disturb.size, disturb.kind);
        } else if (disturb.last != 0 && disturb.kind < 3 && loop >= disturb.first && loop <= disturb.last && guest.disturb) {
            disturbing = std::thread{[&, wait = std::chrono::microseconds{(loop * 7919u) % 70000}] {
                std::this_thread::sleep_for(wait);
                guest.disturb(disturb.address, disturb.size, disturb.kind);
            }};
        }
        g_blocks.copies.clear(), g_blocks.job_of.clear();
        std::map<u32, std::vector<u64>> jobs_in; ///< by queue
        std::map<u32, size_t> begun;
        for (std::map<u32, u64> job; const auto& [event, body] : scene->recorded.events) { // a queue may get the next one while it stands at a wait
            if (Kind(event.kind) == Kind::DingDong) jobs_in[event.queue].push_back(event.number);
            if (Kind(event.kind) == Kind::CommandBuffer && event.queue != 0 && !(Recorded::As<RytyReplay::Commands>(body).flags & RytyReplay::Nested)) {
                if (const size_t number = begun[event.queue]++; number < jobs_in[event.queue].size()) job[event.queue] = jobs_in[event.queue][number];
            }
            if (Kind(event.kind) == Kind::Label && job.contains(event.queue)) g_blocks.job_of[event.number] = job[event.queue];
        }
        for (const auto& [event, body] : scene->recorded.events) {
            switch (Kind(event.kind)) {
            case Kind::Signals: tape_signals(Recorded::As<RytyReplay::SignalState>(body)); break;
            case Kind::Memory: writes.push_back({body, event.queue == 1}); break;
            case Kind::Label:
                if (g_tape.on) g_tape.label_read_at[event.queue & 63].push_back(event.tsc);
                ++decoded[event.queue & 63];
                break;
            case Kind::CommandBuffer:
            case Kind::Rewind:
            case Kind::Wait: ++decoded[event.queue & 63]; break;
            case Kind::Submit: {
                write_memory(event.number, 0);
                const auto head = Recorded::As<RytyReplay::SubmitHead>(body);
                if (g_tape.on) {
                    g_blocks.Tables();
                    catch_up(event.number), TapeSubmission(guest);
                    guest.submission(g_tape.submission), g_tape.drawing = g_tape.submission;
                    g_frame_memory.mapped = &mapped, g_frame_memory.Keep();
                    g_tape.handed_at[g_tape.submission] = {0, event.tsc};
                    ++g_tape.labels_first[0][s32(guest.labels_come(0)) - s32(g_tape.label_read_at[0].size())];
                    auto& jobs = g_tape.before_drawing[g_tape.submission];
                    for (u32 queue = 1; queue < 64; ++queue) jobs[queue] = guest.labels_come(queue), ++g_tape.labels_first[queue][s32(jobs[queue]) - s32(g_tape.label_read_at[queue].size())];
                    g_tape.steps.push_back({.what = Tape::Do::Submit, .number = g_tape.submission, .at = g_tape.Keep(body + sizeof(head), head.count * sizeof(RytyReplay::Pair) / 4), .count = head.count});
                }
                std::vector<const u32*> draws(head.count), constants(head.count);
                std::vector<u32> draw_bytes(head.count), constant_bytes(head.count);
                for (u32 i = 0; i < head.count; ++i) {
                    const auto pair = Recorded::As<RytyReplay::Pair>(body + sizeof(head) + i * sizeof(RytyReplay::Pair));
                    draws[i] = reinterpret_cast<const u32*>(pair.draws), constants[i] = reinterpret_cast<const u32*>(pair.constants);
                    draw_bytes[i] = pair.draw_bytes, constant_bytes[i] = pair.constant_bytes;
                }
                if (guest.submit(head.count, draws.data(), draw_bytes.data(), constants.data(), constant_bytes.data()) != 0) Fail("a submission");
                break;
            }
            case Kind::DingDong: {
                const auto head = Recorded::As<RytyReplay::DingDongHead>(body);
                const auto queue = std::ranges::find(scene->queues, event.queue, &Queue::number);
                if (queue == scene->queues.end()) Fail("a compute queue that is not known");
                const auto* const words = reinterpret_cast<const u32*>(body + sizeof(head));
                write_memory(event.number, event.queue);
                give_words(give_words, event.number, event.queue, words, head.words);
                std::vector<u32> ring(words, words + head.words);
                g_blocks.Tables();
                g_blocks.Move(ring, event.number);
                auto& earlier = in_ring[event.queue]; // the last first
                u32 before = 0, words_since = head.words;
                for (const auto& [submission, words_then] : earlier) {
                    if ((words_since += words_then) + 16 <= queue->state.ring_words) continue;
                    before = submission;
                    break;
                }
                for (u32 i = 0; i < head.words; ++i) {
                    Put(reinterpret_cast<u64>(reinterpret_cast<u32*>(queue->state.ring) + (head.from + i) % queue->state.ring_words), &ring[i], 4, &before);
                }
                earlier.push_front({g_tape.submission + 1, head.words});
                if (earlier.size() > 256) earlier.pop_back();
                if (g_tape.on) {
                    catch_up(event.number), TapeSubmission(guest);
                    guest.submission(g_tape.submission);
                    g_tape.handed_at[g_tape.submission] = {event.queue, event.tsc};
                    ++g_tape.labels_first[0][s32(guest.labels_come(0)) - s32(g_tape.label_read_at[0].size())];
                    auto& jobs = g_tape.before_drawing[g_tape.submission];
                    for (u32 queue = 1; queue < 64; ++queue) jobs[queue] = guest.labels_come(queue), ++g_tape.labels_first[queue][s32(jobs[queue]) - s32(g_tape.label_read_at[queue].size())];
                    g_tape.steps.push_back({.what = Tape::Do::DingDong, .queue = event.queue, .number = g_tape.submission, .count = head.to});
                }
                guest.ding_dong(event.queue, head.to);
                break;
            }
            case Kind::SubmitDone:
                if (g_tape.on) g_tape.steps.push_back({.what = Tape::Do::SubmitDone});
                guest.submit_done();
                break;
            default: break;
            }
        }
        // One picture is shown a loop, or the renderer's picture number would stand still.
        const auto flip = [&](s32 index) {
            if (g_tape.on) g_tape.steps.push_back({.what = Tape::Do::Flip, .queue = u32(index), .number = loop});
            guest.flip(guest.handle, index, 5, loop);
        };
        flip(scene->flips.empty() ? scene->shown : scene->flips.front());
        for (size_t i = 1; loop >= options.loops && i < scene->flips.size(); ++i) flip(scene->flips[i]); // two recorded as one
        const int left = guest.drain(options.limit_ms);
        if (disturbing.joinable()) disturbing.join();
        if (left != 0) {
            std::printf("HANGS in loop %u (drain says %d)\n", loop, left);
            tell_waits(~u64{0});
            End(Hangs);
        }
        TapePicture(guest);
        if (g_tape.on) g_tape.steps.push_back({.what = Tape::Do::Picture, .queue = loop});
        std::printf("loop %u done%s\n", loop, warming ? " (warming up)" : ""), std::fflush(stdout);
        if (warming) continue;
        LookAtHeap(options, loop, "the picture was played");
        for (u32 i = 0; loop == options.gap_after && i < options.gap; ++i) {
            guest.submit_done();
            guest.flip(guest.handle, scene->flips.empty() ? scene->shown : scene->flips.front(), 5, loop);
            if (guest.drain(options.limit_ms) != 0) Fail("a picture with nothing in it");
        }
        times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
        if (options.dump > 1) {
            std::ofstream{options.result.parent_path() / ("dump-" + options.result.stem().string() + "-" + std::to_string(loop) + ".bin"), std::ios::binary}
                .write(reinterpret_cast<const char*>(options.dump), std::streamsize(kBlock));
        }
        // Between the first loops, which build pipelines, and those whose results are read.
        constexpr u32 Settled = 20;
        static std::map<std::string, double> before;
        if (loop == Settled) before = ThreadWork();
        if (loop + 1 == options.skip && loop > Settled) {
            std::vector<std::pair<double, std::string>> threads;
            for (const auto& [name, ms] : ThreadWork()) threads.emplace_back((ms - before[name]) / (loop - Settled), name);
            std::ranges::sort(threads, std::greater{});
            std::vector<double> settled(times.begin() + Settled + 1, times.end());
            std::ranges::sort(settled);
            std::printf("loops %u to %u: a picture takes %.2f ms (the middle one); work a picture:", Settled + 1, loop, settled[settled.size() / 2]);
            for (size_t i = 0; i < std::min<size_t>(threads.size(), 6); ++i) std::printf(" %s %.2f ms,", threads[i].second.c_str(), threads[i].first);
            std::printf("\n");
        }
        if (loop < options.skip) continue;
        for (const auto& [begin, end] : options.pictures > 1 && !options.memory_too ? std::vector<Mapped>{} : mapped) {
            for (u64 part = begin; part < end; part += kBlock) {
                const u64 size = std::min(kBlock, end - part);
                result << loop << ' ' << std::hex << part << ' ' << guest.hash(part, size) << std::dec << '\n';
            }
        }
        // Pictures of one place, shape and level are told apart by the order they were written in.
        struct Reading {
            std::ofstream& result;
            std::map<std::string, u32> met;
            std::filesystem::path look;
            u32 loop, left_out;
            bool light;  ///< of a series, what the game kept
            u32 number; ///< of the picture
        } reading{.result = result, .met = {}, .look = {}, .loop = loop, .left_out = 0, .light = pictures > 1 && options.small,
                  .number = loop < options.loops ? 0 : start + loop - options.loops + 1};
        if (loop + 1 == loops || reading.number != 0) reading.look = options.look;
        if (!reading.look.empty()) std::filesystem::create_directories(reading.look);
        const int unread = guest.pictures([](void* context, const RytyReplay::Picture* picture, const std::uint8_t* bytes) {
            auto& reading = *static_cast<Reading*>(context);
            const auto& p = *picture;
            const std::string name = RytyReplay::PictureName(p), key = name + "-" + std::to_string(reading.met[name]++);
            reading.left_out += bytes == nullptr;
            reading.result << reading.loop << ' ' << key << ' ' << std::hex << (bytes ? p.hash : 0) << std::dec << '\n';
            // RYTY_REPLAY_KEEP=<hex address>: every picture that begins there, of each loop, beside the results.
            static const u64 wanted = [] { const char* const env = std::getenv("RYTY_REPLAY_KEEP"); return env ? std::strtoull(env, nullptr, 16) : 0ull; }();
            if (bytes && wanted != 0 && p.address == wanted) {
                std::filesystem::create_directories("kept");
                std::ofstream{"kept/" + std::to_string(reading.number) + "-" + key + ".raw", std::ios::binary}.write(reinterpret_cast<const char*>(bytes), std::streamsize(p.bytes));
            }
            if (bytes && !reading.look.empty() && reading.light) {
                char number[8];
                std::snprintf(number, sizeof(number), "%03u-", reading.number);
                const auto keep = [&](const char* end, const char* data, u64 size) { std::ofstream{reading.look / (number + key + end), std::ios::binary}.write(data, std::streamsize(size)); };
                if (RytyReplay::IsLight(p)) keep(".raw", reinterpret_cast<const char*>(bytes), p.bytes);
                if (RytyReplay::IsDisplay(p)) {
                    const std::string small = RytyReplay::Shrunk(p, bytes);
                    keep("-small.raw", small.data(), small.size());
                }
            } else if (bytes && !reading.look.empty() && p.mip == 0 && p.width >= 256) {
                char number[8]{};
                if (reading.number != 0) std::snprintf(number, sizeof(number), "%03u-", reading.number); // of a series: as the recorder names them
                std::ofstream{reading.look / (number + key + ".raw"), std::ios::binary}.write(reinterpret_cast<const char*>(bytes), std::streamsize(p.bytes));
            }
        }, &reading, options.small);
        LookAtHeap(options, loop, "the card's pictures were read");
        if (unread != 0) Fail("the card's pictures cannot be read");
        if (loop + 1 == loops && not_seen) std::printf("%llu labels could not be waited for: they repeat their value\n", not_seen);
        if (loop + 1 == loops) {
            if (pages_written) std::printf("%llu pages written before their submissions, %llu times a queue was waited for, %llu labels not; %llu times it was behind the game, %llu times the card was waited for\n", pages_written, pages_waited, late, times_behind,
                                           times_card);
            std::printf("%zu kinds of pictures, %u levels not read; %llu passes were shared in all\n", reading.met.size(), reading.left_out, guest.sections());
        }
    }
    result.close();
    if (options.flight) {
        g_tape.on = false;
        guest.note(0);
        std::printf("%u jobs got copies of their blocks, %u pages in all, %u had none; %u entries in tables\n", g_blocks.jobs, g_blocks.pages, g_blocks.without, g_blocks.tables);
        std::printf("%u places of pictures the card has drawn; %.1f KB a picture of changes there were left to it, and %.1f KB of what its jobs worked out\n", g_drawn.count, double(g_drawn.left) / 256 / std::max<size_t>(g_tape.labels.size(), 1),
                    double(g_drawn.jobs) / 256 / std::max<size_t>(g_tape.labels.size(), 1));
        std::printf("%.1f KB a picture were right already and are on the tape all the same\n", double(g_tape.again) / 256 / std::max<size_t>(g_tape.labels.size(), 1));
        std::printf("the tape: %zu steps, %.1f MB, %u submissions; %u times a queue did not go on where it was\n", g_tape.steps.size(), double(g_tape.words.size()) / (1 << 18), g_tape.submission, rings_moved);
        struct Held {
            std::map<std::string, u64> pictures;
            std::filesystem::path look;
        };
        const auto hold = [&](Held& held) {
            if (!held.look.empty()) std::filesystem::create_directories(held.look);
            if (guest.pictures([](void* context, const RytyReplay::Picture* picture, const std::uint8_t* bytes) {
                    auto& held = *static_cast<Held*>(context);
                    std::string key = RytyReplay::PictureName(*picture);
                    for (u32 of = 0; held.pictures.contains(key + "-" + std::to_string(of)) || (key += "-" + std::to_string(of), false); ++of) {}
                    held.pictures[key] = bytes ? picture->hash : 0;
                    if (bytes && !held.look.empty() && RytyReplay::IsDisplay(*picture)) {
                        const std::string small = RytyReplay::Shrunk(*picture, bytes);
                        std::ofstream{held.look / (key + "-small.raw"), std::ios::binary}.write(small.data(), std::streamsize(small.size()));
                    }
                }, &held, options.small) != 0) Fail("the card's pictures cannot be read");
        };
        Held careful{.look = options.look.empty() ? options.look : options.look / "careful"}, flown{.look = options.look.empty() ? options.look : options.look / "flown"};
        for (const auto* const one : {&careful, &flown}) {
            if (!one->look.empty()) std::filesystem::create_directories(one->look);
        }
        hold(careful);
        // What the careful run's card came to have of the game's memory it has from the beginning now, as in the game: to register it
        // took the recorder a third of its time.
        std::vector<Mapped> with_card;
        const auto note = [&](u64 begin, u64 end) {
            for (u64 at = begin; at < end; at += 64 << 10) {
                if (!guest.is_imported(at, 64 << 10)) continue;
                if (!with_card.empty() && with_card.back().end == at && (at & 0x1fffff) != 0) {
                    with_card.back().end = at + (64 << 10);
                } else {
                    with_card.push_back({at, at + (64 << 10)});
                }
            }
        };
        for (const auto& [begin, end] : mapped) note(begin, end);
        note(Blocks::kAt, Blocks::kAt + Blocks::kSize);
        std::vector<u64> areas(2 * 4096); // the card's own, as the careful run left them
        areas.resize(2 * std::min<size_t>(guest.regions(areas.data(), 4096), 4096));
        begin_anew();
        u64 imported = 0;
        for (const auto& [begin, end] : with_card) guest.import(begin, end - begin), imported += end - begin;
        std::printf("%.0f MB of the game's memory are with the card already, in %zu pieces\n", double(imported) / (1 << 20), with_card.size());
        if (std::getenv("RYTY_REPLAY_COLD") == nullptr) { // the game's race has long had them
            u64 own = 0;
            for (size_t i = 0; i < areas.size(); i += 2) guest.make_region(areas[i], areas[i + 1]), own += areas[i + 1] - areas[i];
            guest.card_done();
            std::printf("%zu areas of the card's own are made already, %.0f MB\n", areas.size() / 2, double(own) / (1 << 20));
        }
        for (const auto& [state, number] : first_queues) Word(state.read_pointer) = state.read_value, guest.set_queue(number, state.next);
        MEMORYSTATUSEX memory{.dwLength = sizeof(memory)};
        GlobalMemoryStatusEx(&memory);
        std::printf("%.1f GB of memory free, %.1f GB of commit left\n", double(memory.ullAvailPhys) / (1ull << 30), double(memory.ullAvailPageFile) / (1ull << 30));
        g_beginning.Look(mapped, "at the flight's beginning");
        // RYTY_REPLAY_STATIC=<from>,<to>: what changes there from the beginning to the end of a flight and is on the tape nowhere.
        std::array<unsigned long long, 2> still{};
        if (const char* const env = std::getenv("RYTY_REPLAY_STATIC")) std::sscanf(env, "%llx,%llx", &still[0], &still[1]);
        std::map<u64, std::array<u32, 1024>> stood;
        for (u64 page = still[0]; page < still[1]; page += 4096) {
            if (IsMapped(mapped, page, 4096)) std::memcpy(stood[page].data(), reinterpret_cast<const void*>(page), 4096);
        }
        Say("the flight begins");
        std::vector<double> flown_times = Fly(guest, options, set);
        if (guest.drain(options.limit_ms) != 0) Fail("the flight does not end");
        if (!stood.empty()) {
            std::set<u64> taped;
            for (const auto& step : g_tape.steps) {
                if (step.what != Tape::Do::Write) continue;
                const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32;
                for (u64 page = address >> 12; page <= (address + step.count * 4 - 1) >> 12; ++page) taped.insert(page);
            }
            for (const auto& [page, words] : stood) {
                u32 other = 0, first = 0, last = 0;
                for (u32 word = 0; word < 1024; ++word) {
                    if (words[word] != Word(page + word * 4)) first = other++ == 0 ? word : first, last = word;
                }
                if (other != 0) std::printf("still %#llx%s: %u words other, %u to %u; %08x %08x became %08x %08x\n", page, taped.contains(page >> 12) ? " (on the tape)" : "", other, first, last, words[first],
                                            words[std::min(first + 1, 1023u)], Word(page + first * 4), Word(page + std::min(first + 1, 1023u) * 4));
            }
        }
        hold(flown);
        u32 other = 0, missing = 0;
        for (const auto& [name, hash] : careful.pictures) {
            const auto it = flown.pictures.find(name);
            if (it == flown.pictures.end()) {
                ++missing;
            } else if (it->second != hash && ++other <= (std::getenv("RYTY_REPLAY_ALL") ? 1000u : 12u)) {
                std::printf("  other after the flight: %s\n", name.c_str());
            }
        }
        std::printf("after the last picture %u of %zu are other than in the careful run, %u are missing\n", other, careful.pictures.size(), missing);
        std::ranges::sort(flown_times);
        if (!flown_times.empty()) std::printf("flight, a picture: %.2f ms the middle one, nine of ten under %.2f, the slowest %.2f\n", flown_times[flown_times.size() / 2], flown_times[flown_times.size() * 9 / 10], flown_times.back());
    }
    std::ranges::sort(times);
    std::printf("%u loops, a picture takes %.2f ms (the middle one; the first and slowest %.1f)\n", loops, times[times.size() / 2], times.back());
    End(Equal);
}