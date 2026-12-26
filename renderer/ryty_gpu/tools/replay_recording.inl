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

bool SaveMemory(RytyReplay::Share& share) {
    const std::filesystem::path folder = share.folder;
    ULARGE_INTEGER room{};
    if (!GetDiskFreeSpaceExW(folder.c_str(), &room, nullptr, nullptr) || room.QuadPart < u64{20} << 30) {
        std::printf("less than 20 GB free there: not saved\n");
        return false;
    }
    constexpr u64 kPiece = 4 << 20;
    struct Writer {
        HANDLE file = INVALID_HANDLE_VALUE;
        std::uint8_t* piece{};
        std::string index;
        u64 written{}, lost{};
    };
    std::array<Writer, kFiles> writers;
    const HANDLE process = OpenProcess(PROCESS_ALL_ACCESS, FALSE, share.process);
    bool ready = process != nullptr;
    for (u32 i = 0; i < kFiles; ++i) {
        auto& writer = writers[i];
        // Past Windows' cache: beside the game there is no room for it.
        writer.file = CreateFileW((folder / ("memory-" + std::to_string(i) + ".bin")).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_NO_BUFFERING, nullptr);
        writer.piece = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kPiece, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
        writer.index.reserve(4 << 20);
        ready &= writer.file != INVALID_HANDLE_VALUE && writer.piece != nullptr;
    }
    const auto close = [&] {
        for (auto& writer : writers) {
            if (writer.file != INVALID_HANDLE_VALUE) CloseHandle(writer.file);
            if (writer.piece) VirtualFree(writer.piece, 0, MEM_RELEASE);
        }
        if (process) CloseHandle(process);
    };
    std::uint32_t asked = RytyReplay::Asked;
    if (!ready || !share.state.compare_exchange_strong(asked, RytyReplay::Copying)) {
        std::printf(ready ? "the game did not wait\n" : "the files or the process cannot be opened\n");
        close();
        return false;
    }
    struct Piece {
        u64 begin, size;
    };
    struct Closed {
        u64 begin, size;
        DWORD old;
    };
    std::vector<Piece> pieces;
    std::vector<Closed> closed;
    pieces.reserve(1 << 17), closed.reserve(1 << 16);
    std::string index;
    index.reserve(8 << 20);
    u64 committed = 0, slow = 0;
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
                index.append(line.data(), size_t(std::snprintf(line.data(), line.size(), "m %llx %llx %lx %lx\n", first, last - first, info.Protect, info.Type)));
                // Pages the renderer watches are closed. The game stands still: nobody sees them open.
                if ((info.Protect & 0xff) == PAGE_NOACCESS || (info.Protect & 0xff) == PAGE_EXECUTE) {
                    DWORD old = 0;
                    if (VirtualProtectEx(process, reinterpret_cast<void*>(first), last - first, PAGE_READONLY, &old)) closed.push_back({first, last - first, old});
                }
                for (u64 part = first; part < last; part += kPiece) pieces.push_back({part, std::min(kPiece, last - part)});
            }
        };
        range(kImage, kImage + kImageSize);
        range(kArena, kDrivers);
        range(kDriversEnd, kArenaEnd);
        std::atomic<size_t> next{0};
        const auto work = [&](u32 number) {
            auto& writer = writers[number];
            std::array<char, 96> text;
            for (size_t i = 0; good && (i = next.fetch_add(1)) < pieces.size();) {
                const auto [begin, size] = pieces[i];
                SIZE_T got = 0;
                if (!ReadProcessMemory(process, reinterpret_cast<void*>(begin), writer.piece, size, &got) || got != size) {
                    writer.lost += size;
                    continue;
                }
                const auto zero = [&](u64 block) { return AllZero(writer.piece + block, std::min(kBlock, size - block)); };
                for (u64 block = 0; block < size;) {
                    if (zero(block)) {
                        block += kBlock;
                        continue;
                    }
                    u64 behind = block + kBlock;
                    while (behind < size && !zero(behind)) behind += kBlock;
                    const u64 bytes = std::min(behind, size) - block;
                    DWORD done = 0;
                    if (!WriteFile(writer.file, writer.piece + block, DWORD(bytes), &done, nullptr) || done != bytes) good = false;
                    writer.index.append(text.data(), size_t(std::snprintf(text.data(), text.size(), "d %llx %llx %llx %x\n", begin + block, bytes, writer.written, number)));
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
    u64 written = 0, lost = 0;
    for (const auto& writer : writers) index += writer.index, written += writer.written, lost += writer.lost;
    close();
    std::ofstream{folder / "memory.idx", std::ios::binary} << index;
    share.bytes = written;
    std::printf("%s: %llu MB committed, %llu MB written, %llu KB could not be read, %llu MB of a driver's left out; the game stood for %.1f s\n",
                good ? "saved" : "NOT saved", committed >> 20, written >> 20, lost >> 10, slow >> 20, double(stood) / 1000);
    std::fflush(stdout);
    return good;
}

/// Waits for the renderer in the game to ask, until it is ended itself or, with --once, has saved one.
int Record(bool once) {
    const HANDLE file = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(RytyReplay::Share), RytyReplay::kShareName);
    if (!file || GetLastError() == ERROR_ALREADY_EXISTS) Fail("another ryty-replay is waiting already");
    auto* const share = static_cast<RytyReplay::Share*>(MapViewOfFile(file, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(RytyReplay::Share)));
    if (!share) Fail("no shared memory");
    share->version = RytyReplay::kShareVersion;
    share->helper = GetCurrentProcessId();
    Say("waiting for the game to ask");
    while (true) {
        if (share->state == RytyReplay::Asked) {
            const bool saved = SaveMemory(*share);
            std::uint32_t copying = RytyReplay::Copying;
            share->state.compare_exchange_strong(copying, saved ? RytyReplay::Done : RytyReplay::Failed);
            if (once) {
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

/// The recorded memory at its own addresses. Two addresses of the same direct memory become two memories here.
std::vector<Mapped> LoadMemory(const Guest& guest, const std::filesystem::path& folder) {
    std::ifstream index{folder / "memory.idx"};
    std::vector<Mapped> wanted;
    struct Bytes {
        u64 to, size, from;
        u32 file;
    };
    std::vector<Bytes> bytes;
    std::string kind;
    constexpr u64 kPage = 16 << 10;
    while (index >> kind >> std::hex) {
        u64 a = 0, b = 0, c = 0;
        if (kind == "m") {
            u64 protect = 0, type = 0;
            index >> a >> b >> protect >> type;
            if (a < kArena) continue; // the game's program: below
            const u64 begin = a & ~(kPage - 1), end = (a + b + kPage - 1) & ~(kPage - 1);
            if (!wanted.empty() && begin <= wanted.back().end) {
                wanted.back().end = std::max(wanted.back().end, end);
            } else {
                wanted.push_back({begin, end});
            }
        } else {
            u32 number = 0;
            index >> a >> b >> c >> number;
            bytes.push_back({a, b, c, number});
        }
    }
    if (wanted.empty()) Fail("no memory.idx in " + folder.string());
    std::vector<Mapped> mapped;
    u64 missing = 0, total = 0;
    for (const auto& [begin, end] : wanted) {
        const u64 size = end - begin;
        s64 place = -1;
        void* at = reinterpret_cast<void*>(begin);
        if (guest.allocate(0, s64{13824} << 20, size, 0, 3, &place) != 0 || guest.map(&at, size, 0x33, 0x10, place, 0) != 0 || u64(at) != begin) {
            missing += size;
            if (size >= 1 << 20) std::printf("not mapped: %#llx+%#llx\n", begin, size);
            continue;
        }
        mapped.push_back({begin, end});
        total += size;
    }
    if (!VirtualAlloc(reinterpret_cast<void*>(kImage), kImageSize, MEM_COMMIT, PAGE_READWRITE)) Fail("no memory for the game's program");
    const auto there = [&](u64 at, u64 size) {
        if (at >= kImage && at + size <= kImage + kImageSize) return true;
        const auto it = std::ranges::upper_bound(mapped, at, {}, &Mapped::begin);
        return it != mapped.begin() && at + size <= std::prev(it)->end;
    };
    std::atomic<u64> left_out = 0;
    {
        std::vector<std::jthread> threads;
        for (u32 number = 0; number < kFiles; ++number) {
            threads.emplace_back([&, number] {
                const HANDLE file = CreateFileW((folder / ("memory-" + std::to_string(number) + ".bin")).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                                OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (file == INVALID_HANDLE_VALUE) Fail("a file of the memory is missing");
                for (const auto& [to, size, from, of] : bytes) {
                    if (of != number) continue;
                    if (!there(to, size)) {
                        left_out += size;
                        continue;
                    }
                    const LARGE_INTEGER place{.QuadPart = LONGLONG(from)};
                    DWORD done = 0;
                    if (!SetFilePointerEx(file, place, nullptr, FILE_BEGIN) || !ReadFile(file, reinterpret_cast<void*>(to), DWORD(size), &done, nullptr) || done != size) {
                        Fail("the memory's files end early");
                    }
                }
                CloseHandle(file);
            });
        }
    }
    std::printf("memory: %llu MB in %zu pieces; %llu MB could not be mapped, %llu MB of bytes left out\n", total >> 20, mapped.size(), missing >> 20,
                left_out.load() >> 20);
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

Recorded ReadPicture(const std::filesystem::path& folder) {
    Recorded recorded;
    std::ifstream file{folder / "picture.bin", std::ios::binary};
    recorded.data.assign(std::istreambuf_iterator<char>{file}, {});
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

int Play(const Options& options) {
    using RytyReplay::Kind;
    const Recorded recorded = ReadPicture(options.recording);
    const Guest guest = Start(options);
    const auto mapped = LoadMemory(guest, options.recording);

    // Memory as it was before the picture: labels from the last write to the first. (Some lie inside command buffers.)
    const auto labels_back = [&] {
        for (const auto& [event, body] : std::views::reverse(recorded.events)) {
            if (Kind(event.kind) != Kind::Label) continue;
            const auto label = Recorded::As<RytyReplay::LabelWrite>(body);
            if (label.before_bytes) std::memcpy(reinterpret_cast<void*>(label.address), body + sizeof(label) + label.bytes, label.before_bytes);
        }
    };
    labels_back();

    // What was decoded has to be there.
    u32 compared = 0, changed = 0, foreign = 0;
    std::vector<u64> rewinds;
    for (const auto& [event, body] : recorded.events) {
        if (Kind(event.kind) == Kind::Rewind) rewinds.push_back(Recorded::As<RytyReplay::Commands>(body).address);
        if (Kind(event.kind) == Kind::Wait) foreign += Recorded::As<RytyReplay::WaitPacket>(body).memory == 2;
    }
    for (const auto& [event, body] : recorded.events) {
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
    u64 labels_then = 0, labels_now = 0;
    guest.labels(guest.handle, &labels_now);
    for (const auto& [event, body] : recorded.events) {
        if (Kind(event.kind) == Kind::Display) labels_then = Recorded::As<RytyReplay::DisplayState>(body).labels;
        if (Kind(event.kind) != Kind::Wait) continue;
        const auto wait = Recorded::As<RytyReplay::WaitPacket>(body);
        if (wait.memory != 2) continue;
        if (wait.address < labels_then || wait.address >= labels_then + 16 * 8 || !guest.set_state) Fail("a queue waits for a word that is neither the game's nor a flip's");
        const u64 address = labels_now + (wait.address - labels_then);
        Word(wait.packet + 8) = u32(address) | (Word(wait.packet + 8) & 3), Word(wait.packet + 12) = u32(address >> 32);
    }

    // The state the picture begins with.
    struct Queue {
        RytyReplay::QueueState state;
        u32 number;
    };
    std::vector<Queue> queues;
    std::map<s32, std::vector<RytyReplay::DisplaySlot>> groups;
    RytyReplay::SignalState signals{};
    bool signals_known = false;
    std::vector<s32> flips;
    s32 shown = 0;
    for (const auto& [event, body] : recorded.events) {
        switch (Kind(event.kind)) {
        case Kind::Queue: queues.push_back({Recorded::As<RytyReplay::QueueState>(body), event.queue}); break;
        case Kind::Display: shown = std::max(Recorded::As<RytyReplay::DisplayState>(body).shown, 0); break;
        case Kind::Slot: {
            const auto slot = Recorded::As<RytyReplay::DisplaySlot>(body);
            groups[slot.group].push_back(slot);
            break;
        }
        case Kind::Signals:
            if (!signals_known) signals = Recorded::As<RytyReplay::SignalState>(body), signals_known = true;
            break;
        case Kind::Flip: flips.push_back(Recorded::As<RytyReplay::FlipCall>(body).index); break;
        default: break;
        }
    }
    for (const auto& [group, slots] : groups) {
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
    for (const auto& [state, number] : queues) {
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
    set(signals);
    for (const auto& [event, body] : recorded.events) {
        if (Kind(event.kind) == Kind::Registers && guest.set_registers(body, event.bytes) != 0) Fail("the recording is of another build of the renderer");
    }
    std::printf("%zu compute queues, %zu display groups, signals %#x, %u pictures a second at most\n", queues.size(), groups.size(), signals.bits, signals.refreshes);

    // GT7 writes the memory of a compute queue's command buffers again within a picture. Each gets its words back just before it
    // is handed in, and only once the queue that read the ones before is through with them.
    struct Held {
        u64 address;
        u32 queue, words;
        const std::uint8_t* data;
    };
    std::map<std::pair<u32, u64>, std::vector<Held>> held; ///< by queue and address, in the order they were decoded
    for (const auto& [event, body] : recorded.events) {
        if (Kind(event.kind) != Kind::CommandBuffer) continue;
        const auto commands = Recorded::As<RytyReplay::Commands>(body);
        if ((commands.flags & RytyReplay::Held) != 0) {
            held[{event.queue, commands.address}].push_back({commands.address, event.queue, commands.words, body + sizeof(commands)});
        }
    }
    std::map<std::pair<u32, u64>, size_t> used;
    std::vector<Held> read; ///< in this loop
    u64 waited_for = 0;
    // In the order they are decoded: a buffer, then what it calls, which has its own.
    const auto give_words = [&](auto&& self, u32 queue, const u32* words, u32 count) -> void {
        for (u32 at = 0; at < count;) {
            const u32 header = words[at], kind = header >> 30;
            const u32 size = kind == 3 ? ((header >> 16 & 0x3fff) + 2) : kind == 0 ? ((header >> 16 & 0x3fff) + 2) : 1;
            if (kind == 3 && (header >> 8 & 0xff) == 0x3f && at + 3 < count) {
                const u64 address = words[at + 1] | u64{words[at + 2] & 0xffff} << 32;
                const auto it = held.find({queue, address});
                size_t& number = used[{queue, address}];
                if (it != held.end() && number < it->second.size()) {
                    const Held& now = it->second[number++];
                    auto* const to = reinterpret_cast<void*>(address);
                    if (std::memcmp(to, now.data, u64{now.words} * 4) != 0) {
                        for (const Held& before : read) {
                            if (before.address >= address + u64{now.words} * 4 || address >= before.address + u64{before.words} * 4) continue;
                            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds{10};
                            while (!guest.queue_idle(before.queue)) {
                                if (std::chrono::steady_clock::now() > limit) Fail("queue " + std::to_string(before.queue) + " does not finish with commands that are written over");
                                YieldProcessor();
                                ++waited_for;
                            }
                        }
                        std::memcpy(to, now.data, u64{now.words} * 4);
                    }
                    read.push_back(now);
                    self(self, queue, reinterpret_cast<const u32*>(now.data), now.words);
                }
            }
            at += size;
        }
    };

    std::ofstream result{options.result};
    if (!result) Fail("cannot write " + options.result.string());
    Say("playing");
    std::vector<double> times;
    for (u32 loop = 0; loop < options.loops; ++loop) {
        labels_back();
        for (const auto& [state, number] : queues) {
            Word(state.read_pointer) = state.read_value;
            guest.set_queue(number, state.next);
        }
        used.clear(), read.clear();
        const auto from = std::chrono::steady_clock::now();
        for (const auto& [event, body] : recorded.events) {
            switch (Kind(event.kind)) {
            case Kind::Signals: set(Recorded::As<RytyReplay::SignalState>(body)); break;
            case Kind::Submit: {
                const auto head = Recorded::As<RytyReplay::SubmitHead>(body);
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
                const auto queue = std::ranges::find(queues, event.queue, &Queue::number);
                if (queue == queues.end()) Fail("a compute queue that is not known");
                const auto* const words = reinterpret_cast<const u32*>(body + sizeof(head));
                for (u32 i = 0; i < head.words; ++i) {
                    reinterpret_cast<u32*>(queue->state.ring)[(head.from + i) % queue->state.ring_words] = words[i];
                }
                give_words(give_words, event.queue, words, head.words);
                guest.ding_dong(event.queue, head.to);
                break;
            }
            case Kind::SubmitDone: guest.submit_done(); break;
            default: break;
            }
        }
        // One picture is shown a loop, or the renderer's picture number would stand still.
        guest.flip(guest.handle, flips.empty() ? shown : flips.front(), 5, loop);
        if (const int left = guest.drain(options.limit_ms); left != 0) {
            std::printf("HANGS in loop %u (drain says %d)\n", loop, left);
            End(Hangs);
        }
        std::printf("loop %u done\n", loop), std::fflush(stdout);
        times.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
        if (loop < options.skip) continue;
        for (const auto& [begin, end] : mapped) {
            for (u64 part = begin; part < end; part += kBlock) {
                const u64 size = std::min(kBlock, end - part);
                result << loop << ' ' << std::hex << part << ' ' << guest.hash(part, size) << std::dec << '\n';
            }
        }
    }
    result.close();
    std::ranges::sort(times);
    std::printf("%u loops, a picture takes %.2f ms (the middle one; the first and slowest %.1f)\n", options.loops, times[times.size() / 2], times.back());
    End(Equal);
}