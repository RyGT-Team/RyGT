// SPDX-FileCopyrightText: Copyright 2026 RyGT Team
// SPDX-License-Identifier: GPL-2.0-or-later

// DIAG-SGT-522: a series at full speed (--flight). It is played carefully first: that finds out what the game's CPU has written, and when.
// That goes onto a tape, with the submission that had last used the pages. The tape is then played from the same beginning without
// reading files, comparing, or waiting for the card, but for one thing: as the game does, it writes over memory only once the card is
// through with what used it last. Included by replay_recording.inl.

constexpr u64 kRain = 0x10d3a00000, kRainEnd = 0x10d3d00000; ///< its drops: new ones go where no drawing under way looks
constexpr u64 kSpray = 0xf42c900000, kSprayEnd = 0xf42cb00000;
constexpr u64 kJobHeap = 0x1000000000, kJobHeapEnd = 0x1020200000; ///< small blocks, given to the next job as soon as one is done: what comes there early spoils what that one reads
constexpr u64 kFrameMemory = 0x200000000, kFrameMemoryEnd = 0x208000000; ///< GT7's, for a frame's data (as in ryty_replay_record.cpp)

struct Tape {
    enum class Do : u32 { Write, Signals, Submit, DingDong, SubmitDone, Flip, Picture };
    struct Step {
        Do what;
        u32 queue = 0;  ///< or the picture's number, or the display buffer
        u32 number = 0; ///< a submission's; of Write: which of `needs` have to have come
        u32 made = 0;   ///< of Write: the submission the recorder must be through with
        u64 at = 0, count = 0; ///< in `words`
        u32 from = 0; ///< of Write: Tape::from then
        u32 made_in = 0; ///< of such a one: the last submission before it
        u32 until = 0; ///< of Write over what was used in the same picture: the submission that uses it next, or 0
        /// Of Write: the job handed in last has it bound for writing, so it may well be the card's own result, taken for the game's (in this
        /// run the job may come to another one: the spray). It is written at once, not after the job: that one writes over what is its own.
        bool own = false;
    };
    std::vector<Step> steps;
    std::vector<u32> words;
    struct Need {
        u32 queue, number; ///< so many of the queue's labels have come,
        u32 submission;    ///< or the card is through with this one
        auto operator<=>(const Need&) const = default;
    };
    using Labels = std::vector<Need>;
    std::vector<Labels> needs{Labels{}};
    std::map<Labels, u32> needs_at{{Labels{}, 0}};
    std::vector<std::array<u32, 64>> labels; ///< by picture: how many labels each queue had come to at its end
    /// By drawing: how many labels each compute queue had come to when the game handed it in. The game waits for what its jobs work out
    /// for the drawing (its view matrices), and writes nothing then: of such a wait there is no other trace.
    std::map<u32, std::array<u32, 64>> before_drawing;
    std::map<u32, std::pair<u32, u64>> handed_at;       ///< by submission: its queue, and when the game handed it in (the processor's clock)
    std::array<std::vector<u64>, 64> label_read_at;     ///< by queue: when the decoder read its labels in the game, one after the other
    std::array<std::map<s32, u32>, 64> labels_first{};  ///< and how many had come before the first of them, as counted at each submission
    u64 again = 0;        ///< words that were right already
    u64 not_followed = 0; ///< writes over what no label has followed yet
    std::vector<std::pair<u32, std::array<u64, 64>>> through; ///< by submission: how far the decoder was with each queue
    std::map<u32, u64> by_itself; ///< by drawing: how far the decoder comes with it before the jobs behind it are there
    std::array<u64, 64> before{}; ///< in the pictures before this one
    u32 submission = 0;
    u32 drawing = 0; ///< the last one that was
    u32 picture_before = 0, picture_end = 0; ///< the last submission of the picture before the last, and of the last
    u64 next = 0; ///< where the last write ends
    std::vector<std::pair<u64, u64>> rings; ///< written with their jobs alone: what the game had there points to where the jobs were
    bool on = false;
    /// Whose the writes are: 1 a note, 2 a note of a page the card writes, 3 changes after a picture, 4 before one, 0 else; and 8 the card has written there last.
    u32 from = 0;
    /// Writes over what the same picture has used. In the game another thread does them on the side, once a label has come: here they are
    /// put aside for that, until the submission that uses them. These are not known to be used again yet.
    std::vector<u64> to_use;
    static constexpr u64 kLine = 5; ///< writes in the same 32 bytes keep their order
    std::unordered_map<u64, u32> lines_to_use; ///< and where they lie: a later write there must not overtake, so it is put aside with them
    void Lines(const Step& step, bool more) {
        const u64 address = words[step.at] | u64{words[step.at + 1]} << 32;
        for (u64 line = address >> kLine; line <= (address + step.count * 4 - 1) >> kLine; ++line) {
            if (more) {
                ++lines_to_use[line];
            } else if (--lines_to_use[line] == 0) {
                lines_to_use.erase(line);
            }
        }
    }
    void LookForUses(const Guest& guest);
    std::map<std::array<u32, 2>, u64> sums; ///< words by that, and whether the card used them in this picture

    u64 Keep(const void* data, u64 count) {
        const u64 at = words.size();
        const auto* const from = static_cast<const u32*>(data);
        words.insert(words.end(), from, from + count);
        return at;
    }
};
Tape g_tape;

/// GT7's jobs take blocks of 4 KB from here, with a job's commands, constants and labels, and give them back when it is done. While the
/// game was recorded each job was done before the next began, so all took the same few, and at full speed each would wait for the one
/// before. So every job gets a copy of its blocks elsewhere (with --flight, in the careful run, too): the blocks lie to one another as
/// they did, and what points into them is moved along. No job waits for a label of another there; one page holds the last labels of many
/// jobs side by side, so a label is looked for in the copy of its own job.
/// Elsewhere in the heap some thirty pages are given from job to job, too (Learn finds them in the recording): 5 of the 8 ms a picture a
/// flight waited were for those. The game never waits there: what is still in use it does not take.
using s16 = std::int16_t;
using u8 = std::uint8_t;
constexpr u64 kBlocks = 0x10201e0000, kBlocksEnd = 0x1020200000;
struct Blocks {
    static constexpr u64 kAt = 0x1100000000, kSize = u64{512} << 20;
    /// By page of the heap where it lies in a copy, in pages; or -1. Pages side by side stay so, and others are kept apart.
    static inline std::vector<s16> slots = [] {
        std::vector<s16> all((kJobHeapEnd - kJobHeap) >> 12, s16{-1});
        for (u64 page = kBlocks; page < kBlocksEnd; page += 4096) all[(page - kJobHeap) >> 12] = s16((page - kBlocks) >> 12);
        return all;
    }();
    static inline u64 each = kBlocksEnd - kBlocks; ///< bytes of a copy
    static s16 Slot(u64 address) { return address >= kJobHeap && address < kJobHeapEnd ? slots[(address - kJobHeap) >> 12] : s16{-1}; }
    static u64 In(u64 address) { return u64(Slot(address)) << 12 | (address & 4095); } ///< its place in a copy
    static u64 Address(u32 low) { return (kBlocks & ~u64{0xffffffff}) | low; }
    static void Learn(const std::map<u64, u32>& pages) { ///< sorted
        u64 last = 0;
        for (const auto& [page, times] : pages) {
            if (Slot(page) >= 0) continue;
            if (page != last + 4096) each += 4096;
            slots[(page - kJobHeap) >> 12] = s16(each >> 12), each += 4096, last = page;
        }
        each = (each + 0xffff) & ~u64{0xffff};
    }
    struct Copy {
        u64 to = 0;
        std::set<u64> pages;
    };
    std::map<u64, Copy> copies;     ///< of this picture, by the event that handed the job in
    std::map<u64, u64> job_of;      ///< by a label's event
    u32 jobs = 0, pages = 0, without = 0, tables = 0;
    bool on = false;
    /// The game also enters descriptions of buffers in the blocks into tables elsewhere. Those point to a copy, too: by the address of
    /// the word, what the game has there. It is left alone while the game's is the same.
    std::unordered_map<u64, u32> entered;
    std::set<u64> lows;                ///< the first word of each such address
    std::set<u64> entered_in;          ///< pages
    std::vector<u64> entries;          ///< written since the last submission, or what they point to was
    std::map<u64, std::set<u64>> points_to; ///< by page of the blocks: entries

    static bool Points(const u32* words) { // an address, or a buffer's description with its stride
        return (words[1] & 0xffff) == u32(kBlocks >> 32) && Inside(Address(words[0]));
    }
    static bool Inside(u64 address) { return Slot(address) >= 0; }
    void CopyPage(u64 page, u64 to, const std::set<u64>& reached);
    static void Turn(u32* words, size_t count, u64 to, const std::set<u64>& reached);
    void Enter(u64 at, u64 to, const std::set<u64>& reached);
    const std::vector<Mapped>* mapped = nullptr;
    void Tables(); ///< before a submission
    std::array<u32, 2> Theirs(u64 at) const { ///< two words as the game has them
        const auto of = [&](u64 word) { const auto it = entered.find(word); return it == entered.end() ? Word(word) : it->second; };
        return {of(at), of(at + 4)};
    }
    static u64 PageOf(u32 low) { return (kBlocks & ~u64{0xffffffff}) | (low & ~4095u); }
    /// Where the label of that event is written.
    u64 There(u64 address, u64 label) const {
        const auto job = job_of.find(label);
        const auto copy = job == job_of.end() ? copies.end() : copies.find(job->second);
        return copy == copies.end() || !copy->second.pages.contains(address & ~u64{4095}) ? address : copy->second.to + In(address);
    }
    /// The job's words in its queue's ring, changed to where its copy is.
    void Move(std::vector<u32>& ring, u64 event);
};
Blocks g_blocks;
const Guest* g_tape_guest = nullptr;

/// Words that this run had to change: a wait for a flip names a label in the renderer's own memory. The recording has the game's word
/// there, and what was laid after a picture put it back while a flight's decoder still read it. The game writes nothing there.
struct FlipWords {
    std::unordered_map<u64, std::pair<u32, u32>> words; ///< by address: the game's, and what is there for it
    std::bitset<1024> places;                           ///< in a page: most are none of them
    void Set(u64 address, u32 theirs, u32 ours) { words[address] = {theirs, ours}, places.set(address >> 2 & 1023); }
    bool Stands(u64 address, u32 value) const {
        if (!places.test(address >> 2 & 1023)) return false;
        const auto it = words.find(address);
        return it != words.end() && it->second.first == value && it->second.second == Word(address);
    }
};
FlipWords g_flip_words;

void Put(u64 address, u32 value);
/// Memory as the game's CPU writes it: only the words that change. `ring`: a queue's, which the decoder alone reads: the submission that
/// had these words before.
void Put(u64 address, const void* data, u64 bytes, const u32* ring = nullptr) {
    const auto* const from = static_cast<const std::uint8_t*>(data);
    const auto word = [&](u64 at) { u32 value; std::memcpy(&value, from + at, 4); return value; };
    // RYTY_REPLAY_SKIP=<from>,<to>: what is found changed in the card's pages there is not laid, neither before a job nor after a picture.
    static const auto skip = [] {
        std::array<unsigned long long, 2> range{};
        if (const char* const env = std::getenv("RYTY_REPLAY_SKIP")) std::sscanf(env, "%llx,%llx", &range[0], &range[1]);
        return range;
    }();
    if (!ring && address >= skip[0] && address < skip[1] && g_tape.from >= 2) return;
    if (!g_tape.on || (address & 3) != 0 || (bytes & 3) != 0) {
        if (g_tape.on) Fail("a write that is not of whole words");
        std::memcpy(reinterpret_cast<void*>(address), data, bytes);
        return;
    }
    if (!ring) {
        for (const auto& [begin, end] : g_tape.rings) {
            if (address >= end || begin >= address + bytes) continue;
            if (address < begin) Put(address, data, begin - address);
            if (address + bytes > end) Put(end, from + (end - address), address + bytes - end);
            return;
        }
    }
    const bool tables = g_blocks.on && [&] {
        for (u64 page = address >> 12; page <= (address + bytes - 1) >> 12; ++page) {
            if (g_blocks.entered_in.contains(page)) return true;
        }
        return false;
    }();
    if (tables) { // word by word: what the game has there still is left as it is
        for (u64 at = 0; at < bytes; at += 4) {
            const auto it = g_blocks.entered.find(address + at);
            if (it == g_blocks.entered.end()) continue;
            if (it->second == word(at)) {
                if (at != 0) Put(address, data, at, ring);
                if (at + 4 < bytes) Put(address + at + 4, from + at + 4, bytes - at - 4, ring);
                return;
            }
            // The other half of the address is the game's again, too, though it may not have changed.
            const u64 low = g_blocks.lows.contains(address + at) ? address + at : address + at - 4, other = low == address + at ? low + 4 : low;
            const auto half = g_blocks.entered.find(other);
            const std::optional<u32> theirs = half == g_blocks.entered.end() ? std::nullopt : std::optional{half->second};
            g_blocks.lows.erase(low), g_blocks.entered.erase(address + at), g_blocks.entered.erase(other);
            if (theirs) Put(other, *theirs);
        }
    }
    for (u64 at = 0; at < bytes;) {
        const auto same = [&](u64 of) { return Word(address + of) == word(of) || g_flip_words.Stands(address + of, word(of)); };
        if (same(at)) {
            at += 4;
            continue;
        }
        const u64 first = at;
        while (at < bytes && !same(at)) at += 4;
        const u64 count = (at - first) / 4;
        u32 need = 0, its = 0;
        bool same_picture = false, own = false;
        if (!ring) {
            static std::array<u32, 66> labels;
            g_tape.not_followed += !g_tape_guest->last_use(address + first, count * 4, labels.data());
            Tape::Labels wanted;
            for (u32 queue = 0; queue < 64; ++queue) {
                if (labels[queue] == 0) continue;
                // All that was handed in is done here. A label that has not come is still to be handed in, and the game cannot have waited for
                // it: what used the memory was through.
                const bool to_come = labels[queue] > g_tape_guest->labels_come(queue);
                wanted.push_back({queue, to_come ? ~0u : labels[queue], std::max(labels[64 + (queue != 0)], 1u)});
            }
            const auto [place, fresh] = g_tape.needs_at.try_emplace(wanted, u32(g_tape.needs.size()));
            if (fresh) g_tape.needs.push_back(wanted);
            need = place->second;
            its = g_tape.from | (g_tape_guest->card_wrote((address + first) & ~u64{4095}) ? 8 : 0);
            own = g_tape.from == 2 && labels[65] == g_tape.submission && !(address + first >= kJobHeap && address + first < kJobHeapEnd);
            for (u64 of = first; own && of < at; of += 4) own = g_tape_guest->card_wrote_now(address + of);
            const bool now = !g_tape.labels.empty() && std::ranges::any_of(wanted, [](const auto& one) { return one.number > g_tape.labels.back()[one.queue]; });
            g_tape.sums[{its, now}] += count;
            same_picture = now || std::ranges::any_of(wanted, [](const auto& one) { return one.submission > g_tape.picture_before; });
        }
        const u32 made = ring ? *ring : 0;
        Tape::Step* const before = g_tape.steps.empty() ? nullptr : &g_tape.steps.back();
        if (before && before->what == Tape::Do::Write && before->number == need && before->made == made && before->from == its && before->own == own && g_tape.next == address + first) { // it goes on
            g_tape.Keep(from + first, count);
            const bool tracked = !g_tape.to_use.empty() && g_tape.to_use.back() == g_tape.steps.size() - 1;
            if (tracked) g_tape.Lines(*before, false);
            before->count += count;
            if (tracked) g_tape.Lines(*before, true);
        } else {
            const std::array<u32, 2> place{u32(address + first), u32((address + first) >> 32)};
            g_tape.steps.push_back({.what = Tape::Do::Write, .number = need, .made = made, .at = g_tape.Keep(place.data(), 2), .count = count, .from = its, .made_in = g_tape.submission, .own = own});
            // Only what waits for the drawing alone. With what jobs use, too, a flight had draws without end (the card stood for a second).
            // And not in the game's memory for a frame's data: the decoder reads tables there, of which there is no
            // note, before anything else does; and two pictures never have the same of it (Complete in gt7_late_frames.cpp).
            const bool for_drawing = !(address + first >= kFrameMemory && address + first < kFrameMemoryEnd) && std::ranges::all_of(g_tape.needs[need], [](const auto& one) { return one.queue == 0; });
            bool behind = false;
            for (u64 line = (address + first) >> Tape::kLine; !ring && !behind && !g_tape.lines_to_use.empty() && line <= (address + at - 1) >> Tape::kLine; ++line) behind = g_tape.lines_to_use.contains(line);
            g_tape.Keep(from + first, count);
            if ((same_picture && for_drawing) || behind) g_tape.to_use.push_back(g_tape.steps.size() - 1), g_tape.Lines(g_tape.steps.back(), true);
        }
        g_tape.next = address + at;
        for (u64 of = first; of < at; of += 4) Word(address + of) = word(of);
        if (g_blocks.on && Blocks::Inside(address)) {
            for (u64 page = (address + first) & ~u64{4095}; page < address + at; page += 4096) {
                if (const auto it = g_blocks.points_to.find(page); it != g_blocks.points_to.end()) g_blocks.entries.insert(g_blocks.entries.end(), it->second.begin(), it->second.end()), g_blocks.points_to.erase(it);
            }
        } else if (g_blocks.on && (address < Blocks::kAt || address >= Blocks::kAt + Blocks::kSize)) {
            for (u64 of = first; of < at; of += 4) {
                if (Blocks::Inside(Blocks::Address(word(of)))) g_blocks.entries.push_back(address + of);
                if ((word(of) & 0xffff) == u32(kBlocks >> 32) && ((address + of) & 4095) != 0) g_blocks.entries.push_back(address + of - 4);
            }
        }
    }
}
void Put(u64 address, u32 value) {
    Put(address, &value, 4);
}

/// A word the game has set and that is right here already, in memory for a frame's data: the card may have made it so, and need not have
/// yet in a flight, where what the memory was used for before would stay. It goes onto the tape all the same; nothing is waited for.
void PutAgain(u64 address, u32 value) {
    if (!g_tape.on || address < kFrameMemory || address >= kFrameMemoryEnd) return;
    const u32 its = g_tape.from;
    Tape::Step* const before = g_tape.steps.empty() ? nullptr : &g_tape.steps.back();
    if (before && before->what == Tape::Do::Write && before->number == 0 && before->made == 0 && before->from == its && before->own && g_tape.next == address) {
        g_tape.Keep(&value, 1), ++before->count;
    } else {
        const std::array<u32, 2> place{u32(address), u32(address >> 32)};
        g_tape.steps.push_back({.what = Tape::Do::Write, .at = g_tape.Keep(place.data(), 2), .count = 1, .from = its, .made_in = g_tape.submission, .own = true});
        g_tape.Keep(&value, 1);
    }
    g_tape.next = address + 4;
    ++g_tape.again;
}

void Blocks::Move(std::vector<u32>& ring, u64 event) {
    if (!on) return;
    std::set<u64> reached, opened, called; ///< pages, those that are pointed to, and command buffers elsewhere, which may lead back into the blocks
    std::vector<u64> open, there;  ///< (there: words in those that do)
    std::vector<std::pair<u64, u32>> open_there;
    const auto look = [&](const auto& word, size_t count, u64 from) {
        for (size_t i = 0; i + 1 < count; ++i) {
            const std::array<u32, 2> two{word(i), word(i + 1)};
            if (Points(two.data())) {
                const u64 page = PageOf(two[0]);
                if (opened.insert(page).second) open.push_back(page);
                reached.insert(page);
                if (Inside(page + 4096)) reached.insert(page + 4096); // (what begins near a page's end goes on in the next)
                if (from != 0) there.push_back(from + i * 4);
            } else if ((two[0] & 0xffffff00) == 0xc0023f00 && i + 3 < count) { // a call
                const u64 address = two[1] | u64{word(i + 2) & 0xffff} << 32;
                const u32 words = word(i + 3) & 0xfffff;
                if (address > 0x100000000 && !Inside(address) && IsMapped(*mapped, address, u64{words} * 4) && called.insert(address).second) open_there.emplace_back(address, words);
            }
        }
    };
    look([&](size_t i) { return ring[i]; }, ring.size(), 0);
    size_t next = 0, next_there = 0;
    while (next < open.size() || next_there < open_there.size()) {
        if (next < open.size()) {
            const auto* const words = reinterpret_cast<const u32*>(open[next++]);
            look([&](size_t i) { return words[i]; }, 1024, 0);
        } else {
            const auto [address, count] = open_there[next_there++];
            look([&](size_t i) { return Theirs(address + i * 4)[0]; }, count, address);
        }
    }
    if (reached.empty()) {
        ++without;
        return;
    }
    const u64 to = kAt + u64{jobs++} % (kSize / each) * each;
    for (const u64 page : reached) CopyPage(page, to, reached);
    Turn(ring.data(), ring.size(), to, reached);
    for (const u64 at : there) Enter(at, to, reached);
    copies[event] = {.to = to, .pages = std::move(reached)};
}

/// A word pair of the game's outside of the blocks points to the copy.
void Blocks::Enter(u64 at, u64 to, const std::set<u64>& reached) {
    auto words = Theirs(at);
    const auto theirs = words;
    entered.erase(at), entered.erase(at + 4), lows.erase(at);
    Turn(words.data(), 2, to, reached);
    Put(at, words.data(), 8);
    if (!g_tape.on) return; // (warming up: nobody looks after it)
    entered[at] = theirs[0], entered[at + 4] = theirs[1], lows.insert(at);
    entered_in.insert(at >> 12), entered_in.insert((at + 4) >> 12);
}

/// What points into the pages points to their copies.
void Blocks::Turn(u32* words, size_t count, u64 to, const std::set<u64>& reached) {
    for (size_t i = 0; i + 1 < count; ++i) {
        if (!Points(words + i) || !reached.contains(PageOf(words[i]))) continue;
        const u64 now = to + In(Address(words[i]));
        words[i] = u32(now), words[i + 1] = (words[i + 1] & ~0xffffu) | u32(now >> 32);
    }
}

void Blocks::CopyPage(u64 page, u64 to, const std::set<u64>& reached) {
    alignas(64) std::array<u32, 1024> copy;
    std::memcpy(copy.data(), reinterpret_cast<const void*>(page), sizeof(copy));
    Turn(copy.data(), copy.size(), to, reached);
    Put(to + In(page), copy.data(), sizeof(copy));
    ++pages;
}

void Blocks::Tables() {
    if (!on) return;
    std::ranges::sort(entries);
    const auto [first, last] = std::ranges::unique(entries);
    entries.erase(first, last);
    std::set<u64> reached;
    std::vector<u64> found;
    for (const u64 at : std::exchange(entries, {})) {
        if ((at & 4095) == 4092) continue;
        const auto words = Theirs(at);
        if (!Points(words.data()) || words[1] >> 16 == 0) continue; // (without a stride: the game's own books)
        found.push_back(at);
        for (const u64 page : {PageOf(words[0]), PageOf(words[0]) + 4096}) {
            if (Inside(page)) reached.insert(page);
        }
    }
    if (found.empty()) return;
    const u64 to = kAt + u64{jobs++} % (kSize / each) * each;
    for (const u64 page : reached) CopyPage(page, to, reached);
    for (const u64 at : found) {
        Enter(at, to, reached);
        const u64 page = PageOf(Theirs(at)[0]);
        points_to[page].insert(at), points_to[page + 4096].insert(at);
        ++tables;
    }
    entries.clear();
}

/// Where the renderer's threads stand: module and place in it, for llvm-symbolizer.
void TellThreads() {
    const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 entry{.dwSize = sizeof(entry)};
    for (BOOL more = Thread32First(all, &entry); more; more = Thread32Next(all, &entry)) {
        if (entry.th32OwnerProcessID != GetCurrentProcessId() || entry.th32ThreadID == GetCurrentThreadId()) continue;
        const HANDLE thread = OpenThread(THREAD_ALL_ACCESS, FALSE, entry.th32ThreadID);
        PWSTR name = nullptr;
        if (!thread || FAILED(GetThreadDescription(thread, &name)) || !name || std::wstring_view{name}.find(L"shadGT:Gpu") != 0) {
            if (thread) CloseHandle(thread);
            continue;
        }
        std::array<u64, 24> places{};
        u32 count = 0;
        if (SuspendThread(thread) != DWORD(-1)) {
            alignas(16) CONTEXT context{};
            context.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(thread, &context)) {
                while (context.Rip != 0 && count < places.size()) {
                    places[count++] = context.Rip;
                    DWORD64 base = 0;
                    if (auto* const function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
                        void* data = nullptr;
                        DWORD64 frame = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &data, &frame, nullptr);
                    } else {
                        context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp), context.Rsp += 8;
                    }
                }
            }
            ResumeThread(thread);
        }
        std::printf("thread %ls:", name);
        for (u32 i = 0; i < count; ++i) {
            HMODULE module = nullptr;
            std::array<wchar_t, MAX_PATH> file{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<const wchar_t*>(places[i]), &module);
            GetModuleFileNameW(module, file.data(), DWORD(file.size()));
            std::printf(" %ls+%#llx", module ? std::filesystem::path{file.data()}.filename().c_str() : L"?", places[i] - reinterpret_cast<u64>(module));
        }
        std::printf("\n");
        LocalFree(name), CloseHandle(thread);
    }
    CloseHandle(all);
}

/// Where one of the renderer's threads is, about 1,000 times a second (RYTY_REPLAY_SAMPLE=<its name>): samples.txt, a line each, the
/// innermost place first, as places in the renderer; ? is elsewhere.
class Sampler {
public:
    Sampler() {
        std::array<wchar_t, 128> name{};
        if (!GetEnvironmentVariableW(L"RYTY_REPLAY_SAMPLE", name.data(), DWORD(name.size()))) return;
        const HANDLE all = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 entry{.dwSize = sizeof(entry)};
        for (BOOL more = Thread32First(all, &entry); more && !thread; more = Thread32Next(all, &entry)) {
            if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
            const HANDLE one = OpenThread(THREAD_ALL_ACCESS, FALSE, entry.th32ThreadID);
            PWSTR its = nullptr;
            if (one && SUCCEEDED(GetThreadDescription(one, &its)) && its && std::wstring_view{its} == name.data()) thread = one;
            if (its) LocalFree(its);
            if (one && one != thread) CloseHandle(one);
        }
        CloseHandle(all);
        if (!thread) Fail("no thread of that name to sample");
        const auto renderer = reinterpret_cast<u64>(GetModuleHandleW(L"libSceVideoOut.prx"));
        const auto* const header = reinterpret_cast<const IMAGE_NT_HEADERS64*>(renderer + reinterpret_cast<const IMAGE_DOS_HEADER*>(renderer)->e_lfanew);
        begin = renderer, end = renderer + header->OptionalHeader.SizeOfImage;
        places.reserve(4'000'000);
        worker = std::jthread{[this](std::stop_token stop) {
            timeBeginPeriod(1);
            while (!stop.stop_requested()) {
                Take();
                std::this_thread::sleep_for(std::chrono::microseconds{700});
            }
        }};
    }
    /// What is seen from here on counts: a flight's first pictures make what a race has long made.
    void Begin() { from_here = true; }
    ~Sampler() {
        if (!thread) return;
        worker.request_stop(), worker.join();
        std::ofstream file{"samples.txt"};
        file << std::hex;
        for (const u64 place : places) {
            if (place == ~u64{0}) {
                file << '\n';
            } else if (place >= begin && place < end) {
                file << place - begin << ' ';
            } else {
                file << "? ";
            }
        }
    }

private:
    void Take() {
        if (!from_here) return;
        std::array<u64, 40> found;
        u32 count = 0;
        if (SuspendThread(thread) == DWORD(-1)) return;
        alignas(16) CONTEXT context{};
        context.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(thread, &context)) {
            while (context.Rip != 0 && count < found.size()) { // (nothing is allocated here: the thread may hold the heap's lock)
                found[count++] = context.Rip;
                DWORD64 base = 0;
                if (auto* const function = RtlLookupFunctionEntry(context.Rip, &base, nullptr)) {
                    void* data = nullptr;
                    DWORD64 frame = 0;
                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, function, &context, &data, &frame, nullptr);
                } else {
                    context.Rip = *reinterpret_cast<const DWORD64*>(context.Rsp), context.Rsp += 8;
                }
            }
        }
        ResumeThread(thread);
        places.insert(places.end(), found.begin(), found.begin() + count);
        places.push_back(~u64{0});
    }
    HANDLE thread = nullptr;
    u64 begin = 0, end = 0;
    std::vector<u64> places;
    std::atomic<bool> from_here{false};
    std::jthread worker;
};

void Tape::LookForUses(const Guest& guest) {
    std::erase_if(to_use, [&](u64 index) {
        Step& step = steps[index];
        const u64 address = words[step.at] | u64{words[step.at + 1]} << 32;
        std::array<u32, 66> labels;
        guest.last_use(address, step.count * 4, labels.data());
        const Labels& then = needs[step.number];
        const auto newest = [&](bool graphics) { u32 last = 0; for (const Need& need : then) if ((need.queue == 0) == graphics) last = need.submission; return last; };
        const bool again = labels[64] > std::max(newest(true), step.made_in) || labels[65] > std::max(newest(false), step.made_in);
        // A drawing is still being read when the next submissions are handed in, and what it uses was then said to be used by those.
        if (again) step.until = labels[65] <= std::max(newest(false), step.made_in) && drawing > step.made_in ? drawing : submission, Lines(step, false);
        return again;
    });
}

/// RYTY_REPLAY_CHECK=1: whether GT7's memory for a frame's data is at each drawing of the flight what it was in the careful run. The words
/// of the pictures up to 24 are kept (1.5 GB); it takes time, so such a flight says nothing about speed.
struct FrameMemory {
    static constexpr u64 kAt = kFrameMemory, kEnd = kFrameMemoryEnd, kPictures = 24;
    const bool on = std::getenv("RYTY_REPLAY_CHECK") != nullptr;
    std::vector<std::unordered_map<u64, std::array<u32, 1024>>> pictures; ///< by drawing: the pages that differ from the drawing before
    const std::vector<Mapped>* mapped = nullptr;
    std::unordered_map<u64, std::array<u32, 1024>> now;
    void Keep() {
        if (!on || pictures.size() >= kPictures) return;
        auto& its = pictures.emplace_back();
        for (u64 page = kAt; page < kEnd; page += 4096) {
            if (!IsMapped(*mapped, page, 4096)) continue;
            const auto [at, fresh] = now.try_emplace(page);
            if (!fresh && std::memcmp(at->second.data(), reinterpret_cast<const void*>(page), 4096) == 0) continue;
            std::memcpy(at->second.data(), reinterpret_cast<const void*>(page), 4096);
            its[page] = at->second;
        }
        if (pictures.size() == 1) its = now;
        if (pictures.size() == kPictures) now.clear();
    }
    std::unordered_map<u64, u64> last_write; ///< by word: the step that wrote it last on the tape
    u64 looked_to = 0;
    void Compare(u32 picture, u64 index) {
        if (!on || picture >= pictures.size()) return;
        for (; looked_to < index; ++looked_to) {
            const auto& step = g_tape.steps[looked_to];
            if (step.what != Tape::Do::Write) continue;
            const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32;
            if (address < kAt || address >= kEnd) continue;
            for (u64 i = 0; i < step.count; ++i) last_write[address + i * 4] = looked_to;
        }
        for (const auto& [page, words] : pictures[picture]) now[page] = words;
        u32 pages = 0, told = 0;
        for (const auto& [page, words] : now) {
            u32 other = 0, first = 0;
            for (u32 word = 0; word < 1024; ++word) {
                if (words[word] == Word(page + word * 4)) continue;
                // Only what the tape has as the careful run did: the rest are results of the card.
                const auto at = last_write.find(page + word * 4);
                if (at == last_write.end()) continue;
                const auto& step = g_tape.steps[at->second];
                const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32;
                if (g_tape.words[step.at + 2 + (page + word * 4 - address) / 4] != words[word]) continue;
                if (other++ == 0) first = word;
            }
            if (other == 0) continue;
            ++pages;
            if (picture < 14 || told++ >= 400) continue;
            const auto& step = g_tape.steps[last_write[page + first * 4]];
            std::printf("check picture %u: %#llx, %u words other, there %08x, in the careful run %08x; from %u, made in %u, until %u, now %u;", picture, page + first * 4, other, Word(page + first * 4), words[first], step.from, step.made_in, step.until, g_tape.steps[index].number);
            for (const auto& need : g_tape.needs[step.number]) std::printf(" queue %u submission %u", need.queue, need.submission);
            std::printf("\n");
        }
        std::printf("check picture %u: %u pages are other than in the careful run\n", picture, pages);
    }
};
FrameMemory g_frame_memory;

/// Before each submission of the careful run, once the recorder has made all before it.
void TapeSubmission(const Guest& guest) {
    if (!g_tape.on) return;
    guest.recorded();
    g_tape.LookForUses(guest); // by the submission before this one
    const u32 last = g_tape.submission++;
    auto& [number, progress] = g_tape.through.emplace_back();
    number = last;
    for (u32 of = 0; of < progress.size(); ++of) progress[of] = g_tape.before[of] + guest.progress(of);
}
/// RYTY_REPLAY_STOP=<pictures>: a flight ends after so many, and all of the card's pictures are held against the careful run's as they were
/// after the same one. What is other is told with how much of it, and both are kept in the folder stopped.
struct StoppedAt {
    std::map<std::string, std::vector<std::uint8_t>> careful;
    static u32 Wanted() {
        static const u32 wanted = [] { const char* const env = std::getenv("RYTY_REPLAY_STOP"); return env ? u32(std::atoi(env)) : 0u; }();
        return wanted;
    }
    static void Take(const Guest& guest, std::map<std::string, std::vector<std::uint8_t>>& into) {
        if (guest.pictures([](void* context, const RytyReplay::Picture* picture, const std::uint8_t* bytes) {
                auto& all = *static_cast<std::map<std::string, std::vector<std::uint8_t>>*>(context);
                std::string key = RytyReplay::PictureName(*picture);
                for (u32 of = 1; all.contains(key); ++of) key = RytyReplay::PictureName(*picture) + "-again" + std::to_string(of);
                if (bytes) all[key].assign(bytes, bytes + picture->bytes);
            }, &into, 0) != 0) Fail("the card's pictures cannot be read");
    }
    void Compare(const Guest& guest) const {
        std::map<std::string, std::vector<std::uint8_t>> flown;
        Take(guest, flown);
        std::filesystem::remove_all("stopped"), std::filesystem::create_directories("stopped");
        u32 other = 0, missing = 0;
        for (const auto& [name, bytes] : careful) {
            const auto its = flown.find(name);
            if (its == flown.end() || its->second.size() != bytes.size()) {
                ++missing;
                continue;
            }
            size_t words = 0, first = 0;
            for (size_t at = 0; at + 4 <= bytes.size(); at += 4) {
                if (std::memcmp(&bytes[at], &its->second[at], 4) != 0) first = words++ == 0 ? at : first;
            }
            if (words == 0) continue;
            ++other;
            std::printf("stopped: %6.2f %% of %s are other, from byte %zu on\n", double(words) * 400 / double(bytes.size()), name.c_str(), first);
            std::ofstream{"stopped/" + name + "-careful.raw", std::ios::binary}.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
            std::ofstream{"stopped/" + name + "-flown.raw", std::ios::binary}.write(reinterpret_cast<const char*>(its->second.data()), std::streamsize(bytes.size()));
        }
        std::printf("stopped after picture %u: %u of %zu are other, %u are not there\n", Wanted(), other, careful.size(), missing);
    }
};
StoppedAt g_stopped;

/// The careful run's picture is through.
void TapePicture(const Guest& guest) {
    if (!g_tape.on) return;
    if (StoppedAt::Wanted() != 0 && g_tape.labels.size() + 1 == StoppedAt::Wanted()) StoppedAt::Take(guest, g_stopped.careful);
    for (u32 of = 0; of < g_tape.before.size(); ++of) g_tape.before[of] += guest.progress(of);
    // A drawing is still being decoded when the next job is handed in: two fifths in, it waits for jobs that come behind it. A flight took
    // that for all, and showed the picture before its display was drawn. All of it is what the queue has come to at the picture's end.
    if (const auto drawn = std::ranges::find(g_tape.through, g_tape.drawing, [](const auto& entry) { return entry.first; }); drawn != g_tape.through.end()) g_tape.by_itself[g_tape.drawing] = drawn->second[0];
    static const bool all_of_it = [] { const char* const env = std::getenv("RYTY_REPLAY_COUNTS"); return !env || *env != '0'; }();
    for (auto entry = g_tape.through.rbegin(); all_of_it && entry != g_tape.through.rend() && entry->first >= g_tape.drawing; ++entry) entry->second[0] = g_tape.before[0];
    g_tape.picture_before = std::exchange(g_tape.picture_end, g_tape.submission);
    auto& labels = g_tape.labels.emplace_back();
    for (u32 of = 0; of < labels.size(); ++of) labels[of] = guest.labels_come(of);
}

/// The tape shared among several players, a thread for each of the game's compute queues and one for the drawing (RYTY_REPLAY_PLAYERS=1). GT7 has
/// more than ten threads that hand in jobs and wait for their answers beside each other; a single player had one answer after the other to
/// wait for, 8 of its 15 ms a picture, and no renderer could make it faster than that. A write is done by the player whose submission uses it
/// first. Everything one does that hangs on what another has to do before, by the tape's order, waits for that one: by 32 bytes, from all uses
/// the careful run has noted.
struct Shares {
    struct Seen {
        u32 submission, lane;
        u64 address, size;
    };
    static constexpr u32 kPlayers = 24;
    std::vector<u8> owner;                                          ///< by step
    std::array<std::vector<u32>, kPlayers> steps;                   ///< by player
    std::vector<u32> gates;                                         ///< by step: so many drawings are handed in before it
    std::vector<u32> pictures;                                      ///< by step
    std::vector<u32> hangs_at;                                      ///< by step: where its own begin in `hangs`, or 0
    std::vector<std::array<u32, 2>> hangs{{0, 0}};                  ///< a player and the step it has to be through with; {~0, 0} ends them
    u32 count = 1;                                                  ///< players
    u64 between = 0;                                                ///< orders between two players

    void Make(const Guest& guest) {
        const auto& all = g_tape.steps;
        owner.assign(all.size(), 0), gates.assign(all.size(), 0), pictures.assign(all.size(), 0), hangs_at.assign(all.size(), 0);
        std::array<u8, 64> player_of{};
        std::vector<u32> step_of(g_tape.submission + 2, 0);         ///< by submission
        std::array<std::vector<u32>, 64> of_queue;                  ///< its submissions
        u32 drawings = 0, picture = 0;
        for (u32 i = 0; i < all.size(); ++i) {
            gates[i] = drawings, pictures[i] = picture;
            const auto& step = all[i];
            if (step.what == Tape::Do::Submit) step_of[step.number] = i, of_queue[0].push_back(step.number), ++drawings;
            if (step.what == Tape::Do::DingDong) {
                if (player_of[step.queue] == 0) player_of[step.queue] = u8(count < 12 ? count++ : 11);
                owner[i] = player_of[step.queue], step_of[step.number] = i, of_queue[step.queue].push_back(step.number);
            }
            if (step.what == Tape::Do::Picture) ++picture;
        }
        // What no submission was seen to use, and what the drawing uses: 74,000 pieces a picture, too much for the one that hands it in (it took
        // 6 ms a picture, and all else waited for it). By page, so that hardly any order is between two of them. RYTY_REPLAY_WRITERS=0: as before.
        const u32 writers = [] { const char* const env = std::getenv("RYTY_REPLAY_WRITERS"); return env && *env ? std::min(std::strtoul(env, nullptr, 10), 6ul) : 4ul; }();
        const u8 nobody = u8(count);
        count += writers == 0 ? 1 : 2;
        const u8 for_drawing = u8(count);
        count += writers;
        const auto writer = [&](u8 of, u64 page) { return writers == 0 ? of : of == 0 ? u8(for_drawing + (page * 0x9E3779B1u >> 16) % writers) : of == nobody ? u8(nobody + (page >> 1 & 1)) : of; };
        // The uses, by the submission whose they are. What the drawing uses is told while later jobs are handed in already.
        const void* raw = nullptr;
        const u64 seen_count = guest.uses(&raw);
        const auto* const seen = static_cast<const Seen*>(raw);
        std::vector<std::vector<std::array<u64, 2>>> uses(g_tape.submission + 2); ///< lines from, to
        for (u64 i = 0; i < seen_count; ++i) {
            u32 whose = seen[i].submission;
            if (seen[i].lane < 30 && !of_queue[seen[i].lane].empty()) {
                const auto& its = of_queue[seen[i].lane];
                const auto at = std::ranges::upper_bound(its, whose);
                if (at == its.begin()) continue; // (before the tape)
                whose = *std::prev(at);
            }
            if (whose < uses.size()) uses[whose].push_back({seen[i].address >> 5, (seen[i].address + seen[i].size - 1) >> 5});
        }
        for (auto& its : uses) std::ranges::sort(its), its.erase(std::ranges::unique(its).begin(), its.end());
        std::unordered_map<u64, std::unique_ptr<std::array<u32, 128>>> pages; ///< by 4 KB, of each 32 bytes: a step + 1
        const auto each_line = [&](u64 first, u64 last, bool make, const auto& call) {
            for (u64 line = first; line <= last;) {
                const u64 page = line >> 7, end = std::min(last, (page << 7) + 127);
                const auto at = make ? pages.try_emplace(page).first : pages.find(page);
                if (at != pages.end()) {
                    if (!at->second) at->second = std::make_unique<std::array<u32, 128>>(), at->second->fill(0);
                    for (u64 one = line; one <= end; ++one) call((*at->second)[one & 127]);
                }
                line = end + 1;
            }
        };
        const auto lines = [&](const Tape::Step& step) {
            const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32;
            return std::array<u64, 2>{address >> 5, (address + step.count * 4 - 1) >> 5};
        };
        // Backwards: who uses it next.
        for (u32 i = u32(all.size()); i-- > 0;) {
            const auto& step = all[i];
            if (step.what == Tape::Do::Submit || step.what == Tape::Do::DingDong) {
                for (const auto& [first, last] : uses[step.number]) each_line(first, last, true, [&](u32& its) { its = i + 1; });
            } else if (step.what == Tape::Do::Write) {
                u32 next = 0;
                const auto [first, last] = lines(step);
                each_line(first, last, false, [&](u32& its) { if (its != 0 && (next == 0 || its < next)) next = its; });
                owner[i] = writer(next != 0 ? owner[next - 1] : nobody, first >> 7);
                const u64 address = first << 5;
                for (size_t ring = 0; ring < g_tape.rings.size(); ++ring) { // a queue's own commands
                    if (address < g_tape.rings[ring].first || address >= g_tape.rings[ring].second) continue;
                    u32 at = i; // the hand-in it is for: the next one of a queue that has this ring is not known here, the next one at all is
                    while (at < all.size() && all[at].what != Tape::Do::DingDong) ++at;
                    if (at < all.size()) owner[i] = owner[at];
                }
            }
        }
        pages.clear();
        // Forwards: who wrote it last.
        for (u32 i = 0; i < all.size(); ++i) {
            const auto& step = all[i];
            std::array<u32, kPlayers> after{};
            if (step.what == Tape::Do::Submit || step.what == Tape::Do::DingDong) {
                for (const auto& [first, last] : uses[step.number]) each_line(first, last, false, [&](u32& its) { if (its != 0) after[owner[its - 1]] = std::max(after[owner[its - 1]], its); });
            } else if (step.what == Tape::Do::Write) {
                const auto [first, last] = lines(step);
                each_line(first, last, true, [&](u32& its) {
                    if (its != 0) after[owner[its - 1]] = std::max(after[owner[its - 1]], its);
                    its = i + 1;
                });
            }
            after[owner[i]] = 0;
            for (u32 player = 0; player < kPlayers; ++player) {
                if (after[player] == 0) continue;
                if (hangs_at[i] == 0) hangs_at[i] = u32(hangs.size());
                hangs.push_back({player, after[player]}), ++between;
            }
            if (hangs_at[i] != 0) hangs.push_back({~0u, 0});
            steps[owner[i]].push_back(i);
        }
    }
};

/// Everything is as it was when the tape began. Returns how long each picture took, from when it was through to when the next was.
std::vector<double> Fly(const Guest& guest, const Options& options, const auto& set_signals) {
    using Clock = std::chrono::steady_clock;
    for (const auto& [kind, count] : g_tape.sums) std::printf("taped from %u%s%s: %.1f KB a picture\n", kind[0] & 7, kind[0] & 8 ? ", the card wrote last" : "", kind[1] ? ", used in this picture" : "", double(count) / 256 / std::max<size_t>(g_tape.labels.size(), 1));
    std::printf("%zu kinds of labels to wait for; %llu writes over what no label has followed\n", g_tape.needs.size() - 1, g_tape.not_followed);
    std::vector<std::array<u32, 64>> needed(g_tape.submission + 1); ///< by submission; before the labels are counted anew
    u64 needs_known = 0;
    const u64 tsc_from = __rdtsc();
    Sleep(30);
    LARGE_INTEGER ticks_from, ticks_to, ticks_a_second;
    QueryPerformanceFrequency(&ticks_a_second), QueryPerformanceCounter(&ticks_from);
    const u64 tsc_at = __rdtsc();
    Sleep(50);
    QueryPerformanceCounter(&ticks_to);
    const double tsc_per_ms = double(__rdtsc() - tsc_at) / (double(ticks_to.QuadPart - ticks_from.QuadPart) * 1e3 / double(ticks_a_second.QuadPart));
    (void)tsc_from;
    std::map<std::pair<u32, u32>, std::vector<double>> gaps; ///< by the job's queue and the other's: ms
    std::array<s32, 64> labels_first{};
    for (u32 queue = 0; queue < 64; ++queue) {
        u32 most = 0, all = 0;
        for (const auto& [first, count] : g_tape.labels_first[queue]) {
            all += count;
            if (count > most) most = count, labels_first[queue] = first;
        }
        if (!g_tape.label_read_at[queue].empty()) std::printf("labels of queue %u: %zu on the tape, %d before it (%u of %u submissions say so)\n", queue, g_tape.label_read_at[queue].size(), labels_first[queue], most, all);
    }
    for (u32 submission = 1; submission <= g_tape.submission; ++submission) {
        guest.waits_for(submission, needed[submission].data());
        needs_known += std::ranges::count_if(needed[submission], [](u32 number) { return number != 0; });
        // Did the game wait for what a job uses, before it handed the job in? Not if the job before was only just read then.
        if (const auto handed = g_tape.handed_at.find(submission); handed != g_tape.handed_at.end()) {
            for (u32 queue = 1; queue < 64; ++queue) {
                const auto jobs = g_tape.before_drawing.find(submission);
                const s32 number = s32(std::min(needed[submission][queue], jobs->second[queue])), first = labels_first[queue];
                if (needed[submission][queue] == 0 || number <= first || size_t(number - first) > g_tape.label_read_at[queue].size()) continue;
                gaps[{handed->second.first, queue}].push_back((double(handed->second.second) - double(g_tape.label_read_at[queue][number - first - 1])) / tsc_per_ms);
            }
        }
    }
    std::printf("%llu labels of other queues' jobs are needed by the results used, %.1f a picture\n", needs_known, double(needs_known) / std::max<size_t>(g_tape.labels.size(), 1));
    // The same of what the game writes over: into memory a job or a drawing before still reads, by the replay's reckoning. It was written before the
    // submission behind it was handed in; if that was before the other's label was even read, the game did not wait for it.
    struct Over {
        std::vector<double> ms;
        std::map<u64, u32> soon; ///< places written too soon to have been waited for, by 64 KB
    };
    std::map<std::pair<u32, u32>, Over> over;
    {
        std::set<std::pair<u32, u32>> seen; // (one of each kind of need in a submission)
        std::pair<u32, u64> next{};
        for (u32 i = u32(g_tape.steps.size()); i-- > 0;) {
            const auto& step = g_tape.steps[i];
            if (step.what == Tape::Do::Submit || step.what == Tape::Do::DingDong) {
                next = g_tape.handed_at.at(step.number), seen.clear();
                continue;
            }
            if (step.what != Tape::Do::Write || next.second == 0) continue;
            for (const auto& need : g_tape.needs[step.number]) {
                const s32 at = s32(need.number) - labels_first[need.queue] - 1;
                if (at < 0 || size_t(at) >= g_tape.label_read_at[need.queue].size()) continue;
                const double ms = (double(next.second) - double(g_tape.label_read_at[need.queue][at])) / tsc_per_ms;
                auto& its = over[{next.first, need.queue}];
                if (ms < 0.3) ++its.soon[(g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32) >> 16];
                if (seen.insert({need.queue, need.number}).second) its.ms.push_back(ms);
            }
        }
    }
    for (auto& [queues, its] : over) {
        std::ranges::sort(its.ms);
        std::printf("the game: writes before a submission of queue %u over what one of queue %u reads: %zu times; %.2f ms behind its label's being read (middle; the shortest tenth %.2f), %zu less than 0.3 ms;", queues.first, queues.second,
                    its.ms.size(), its.ms[its.ms.size() / 2], its.ms[its.ms.size() / 10], size_t(std::ranges::lower_bound(its.ms, 0.3) - its.ms.begin()));
        std::vector<std::pair<u32, u64>> places;
        for (const auto& [place, count] : its.soon) places.push_back({count, place});
        std::ranges::sort(places, std::greater{});
        for (size_t i = 0; i < places.size() && i < 5; ++i) std::printf(" %llx (%u)", (unsigned long long)places[i].second << 16, places[i].first);
        std::printf("\n");
    }
    for (auto& [queues, its] : gaps) {
        std::ranges::sort(its);
        std::printf("the game: a job of queue %u uses what one of queue %u has worked out: %zu times; handed in %.2f ms behind its label's being read (middle; the shortest tenth %.2f), %zu before it was read, %zu less than 0.3 ms after\n",
                    queues.first, queues.second, its.size(), its[its.size() / 2], its[its.size() / 10], size_t(std::ranges::lower_bound(its, 0.0) - its.begin()), size_t(std::ranges::lower_bound(its, 0.3) - std::ranges::lower_bound(its, 0.0)));
    }
    guest.labels_anew();
    guest.reset_progress();
    const u32 base = guest.through(); // (0 at the first flight)
    if (base != 0) Fail("one flight a run");
    for (const auto& [number, progress] : g_tape.through) {
        if (number != 0) guest.expect(number, progress.data());
    }
    guest.expect(g_tape.submission, g_tape.before.data());
    if (const char* env = std::getenv("RYTY_REPLAY_TELL")) { // <address>[+<bytes>],..: all that the tape writes there
        for (char* end = nullptr; *env; env = *end ? end + 1 : end) {
            const u64 wanted = std::strtoull(env, &end, 16);
            const u64 behind = wanted + (*end == '+' ? std::strtoull(end + 1, &end, 16) : 4);
            u32 number = 0, last = 0;
            for (const auto& step : g_tape.steps) {
                if (step.what == Tape::Do::Picture) ++number;
                if (step.what == Tape::Do::Submit) std::printf("tell %#llx: the drawing of picture %u is submission %u\n", wanted, number, step.number);
                if (step.what == Tape::Do::Submit || step.what == Tape::Do::DingDong) last = step.number;
                if (step.what != Tape::Do::Write) continue;
                const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32;
                if (behind <= address || wanted >= address + step.count * 4) continue;
                std::printf("tell %#llx: picture %u, after submission %u, from %u, %llu words at %#llx, this one becomes %08x, until %u, own %d, needs", wanted, number, last, step.from, step.count, address,
                            g_tape.words[step.at + 2 + (std::max(wanted, address) - address) / 4], step.until, int(step.own));
                for (const auto& need : g_tape.needs[step.number]) std::printf(" q%u/%u", need.queue, need.submission);
                std::printf("\n");
            }
        }
    }
    if (const char* const at = std::getenv("RYTY_REPLAY_BLOCKS")) { // what of one picture cannot be written before the drawing of it or of the one before is through
        const u32 wanted = u32(std::atoi(at));
        u32 number = 0, last = 0;
        for (const auto& step : g_tape.steps) {
            if (step.what == Tape::Do::Picture) ++number;
            if (step.what == Tape::Do::Submit || step.what == Tape::Do::DingDong) last = step.number;
            if (step.what != Tape::Do::Write || number != wanted) continue;
            for (const auto& need : g_tape.needs[step.number]) {
                u32 of = 0;
                while (of < g_tape.labels.size() && g_tape.labels[of][need.queue] < need.number) ++of;
                if (need.queue != 0 || of + 1 < number) continue;
                std::printf("blocks %#llx %u words, %u pictures ago, from %u, after submission %u, used in %u, may wait for %u\n", g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32, u32(step.count), number - of, step.from, last, need.submission, step.until);
            }
        }
    }
    {   // In some runs a word the drawing uses was not seen used again, and each picture then waited for the last one: 18 to 20 ms instead of 16.
        u64 for_drawing = 0;
        for (const auto& step : g_tape.steps) for_drawing += step.what == Tape::Do::Write && step.until == 0 && (step.from & 7) == 4 && std::ranges::any_of(g_tape.needs[step.number], [](const auto& need) { return need.queue == 0; });
        std::printf("%llu writes behind a picture wait for its drawing%s\n", for_drawing, for_drawing > g_tape.labels.size() / 2 ? ": THIS RUN IS SLOW BY THAT" : "");
    }
    for (const u64 index : g_tape.to_use) { // no use of these was seen; ranges over 1 MB are not looked at. Where the card wrote last it is none of the game's commands: they wait on the side, nobody for them
        if (g_tape.steps[index].from & 8) g_tape.steps[index].until = ~0u - 1;
    }
    // The writes on the side, in the order they have to be there: by the submission that uses them. Writes in the same 32 bytes keep
    // their order: one before another is wanted no later than that one, and one that would overtake goes to the side, too.
    std::vector<u32> side; ///< places in `steps`
    {
        std::unordered_map<u64, std::array<u32, 8>> wanted; ///< by 32 bytes, of each word
        /// `each` gets the 32 bytes and which of their words are the step's.
        const auto lines_of = [&](const Tape::Step& step, const auto& each) {
            const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32, end = address + step.count * 4;
            for (u64 line = address >> Tape::kLine; line <= (end - 1) >> Tape::kLine; ++line) {
                const u64 begin = line << Tape::kLine;
                each(line, u32(std::max(address, begin) - begin) / 4, u32(std::min(end, begin + 32) - begin + 3) / 4);
            }
        };
        for (auto& step : g_tape.steps) {
            if (step.what != Tape::Do::Write || step.made_in == 0) continue;
            if (step.until == 0 && !wanted.empty()) {
                bool behind = false;
                lines_of(step, [&](u64 line, u32 first, u32 last) {
                    const auto it = wanted.find(line);
                    for (u32 word = first; it != wanted.end() && word < last; ++word) behind |= it->second[word] > step.made_in;
                });
                if (behind) step.until = step.made_in + 1;
            }
            if (step.until != 0) lines_of(step, [&](u64 line, u32 first, u32 last) {
                auto& until = wanted[line];
                for (u32 word = first; word < last; ++word) until[word] = std::max(until[word], step.until);
            });
        }
        wanted.clear();
        for (auto step = g_tape.steps.rbegin(); step != g_tape.steps.rend(); ++step) {
            if (step->what != Tape::Do::Write || step->until == 0) continue;
            lines_of(*step, [&](u64 line, u32 first, u32 last) {
                const auto it = wanted.find(line);
                for (u32 word = first; it != wanted.end() && word < last; ++word) {
                    if (it->second[word] != 0) step->until = std::min(step->until, it->second[word]);
                }
            });
            lines_of(*step, [&](u64 line, u32 first, u32 last) { std::fill(wanted[line].begin() + first, wanted[line].begin() + last, step->until); });
        }
        for (size_t i = 0; i < g_tape.steps.size(); ++i) {
            if (g_tape.steps[i].what == Tape::Do::Write && g_tape.steps[i].until != 0) side.push_back(u32(i));
        }
        std::ranges::stable_sort(side, {}, [](u32 i) { return g_tape.steps[i].until; });
    }
    // Somebody who samples the threads waits for this, and gets three seconds to begin.
    if (const HANDLE begins = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\RytyReplayFlight")) SetEvent(begins), CloseHandle(begins), Sleep(3000);
    const bool several = [] { const char* const env = std::getenv("RYTY_REPLAY_PLAYERS"); return env && *env == '1'; }();
    Shares shares;
    if (several) {
        const auto from = Clock::now();
        shares.Make(guest), side.clear();
        std::printf("%u players; %.1f orders between two of them a picture; worked out in %.1f s. Their steps:", shares.count, double(shares.between) / std::max<size_t>(g_tape.labels.size(), 1),
                    std::chrono::duration<double>(Clock::now() - from).count());
        for (u32 player = 0; player < shares.count; ++player) std::printf(" %zu", shares.steps[player].size());
        std::printf("\n");
    }
    if (const char* const shown = std::getenv("RYTY_REPLAY_WINDOW"); shown && *shown == '1') { // who watches hears that it begins: it does not take long
        for (int i = 0; i < 3; ++i) Beep(1100, 120), Sleep(500);
    }
    u64 waits = 0, waits_made = 0, pushed = 0;
    double waited_made = 0, waited = 0, waited_pace = 0;
    std::vector<Clock::time_point> done, recorded, handed_in, first_in; ///< by picture: through, recorded, its last and its first submission handed in
    std::vector<u32> ends; ///< by picture: its last submission
    std::vector<double> times;
    const auto look = [&] { // which pictures are through by now
        while (recorded.size() < ends.size() && guest.made() >= ends[recorded.size()]) recorded.push_back(Clock::now());
        while (done.size() < ends.size() && guest.through() >= ends[done.size()]) done.push_back(Clock::now());
    };
    u32 last = 0; ///< the submission handed in last
    // What each player waits for right now, for the one that watches them (Chain): what it is << 56 | of whom << 32 | which.
    enum Waits : u64 { Works, Another, Drawing, Recorder, Label, Card, Decoder };
    std::array<std::atomic<u64>, Shares::kPlayers> waits_now{};
    std::array<std::atomic<u64>, Shares::kPlayers> writes_now{}; ///< and where it is about to write (0: it hands a job in)
    struct Waiting {
        std::atomic<u64>& now;
        Waiting(std::atomic<u64>& now_, u64 what, u64 whom, u64 which) : now{now_} { now.store(what << 56 | whom << 32 | u32(which), std::memory_order_release); }
        ~Waiting() { now.store(0, std::memory_order_release); }
    };
    const auto wait_for = [&](u32 submission, double& sum, u32 (*reached)()) {
        if (reached() >= submission) return;
        const Waiting waiting{waits_now[0], reached == guest.made ? Recorder : Card, 0, submission};
        const auto from = Clock::now();
        const auto limit = from + std::chrono::milliseconds{options.limit_ms};
        auto push = from + std::chrono::microseconds{500};
        ++(reached == guest.made ? waits_made : waits);
        while (reached() < submission) {
            look();
            const auto now = Clock::now();
            if (now > push) guest.hand_in(), ++pushed, push = now + std::chrono::milliseconds{2};
            if (now > limit) {
                std::printf("HANGS: submission %u of %u does not come through; the recorder is at %u, the card at %u, handed in %u\n", submission, g_tape.submission, guest.made(), guest.through(), last);
                const auto wanted = std::ranges::find(g_tape.through, submission, [](const auto& entry) { return entry.first; });
                for (u32 of = 0; wanted != g_tape.through.end() && of < 64; ++of) {
                    if (guest.progress(of) < wanted->second[of]) std::printf("  queue %u is at %llu, it has to be at %llu\n", of, guest.progress(of), wanted->second[of]);
                }
                std::fflush(stdout), guest.drain(1000); // (says what stands)
                TellThreads();
                End(Hangs);
            }
            YieldProcessor();
        }
        sum += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    u32 last_need = 0;
    // As the game waits: nothing but the renderer hands in what the label hangs on. (If it never does, that is said, and done here.)
    const auto come = [&](const Tape::Need& need) { return guest.labels_come(need.queue) >= need.number || guest.through() >= need.submission; };
    // RYTY_REPLAY_WAITS=0, a what-if: no label is waited for. The pictures are wrong then, but it shows how fast the renderer could be if the
    // game's part never held it up; two pictures are under way at most, as ever.
    static const bool waits_on = [] { const char* const env = std::getenv("RYTY_REPLAY_WAITS"); return !env || *env != '0'; }();
    const auto wait_label = [&](const Tape::Need& need) {
        if (!waits_on || come(need)) return;
        const Waiting waiting{waits_now[0], Label, need.queue, need.number};
        const auto from = Clock::now();
        const auto limit = from + std::chrono::milliseconds{options.limit_ms};
        auto push = from + std::chrono::microseconds{500};
        ++waits;
        while (!come(need)) {
            look();
            const auto now = Clock::now();
            if (now > push) guest.hand_in(), ++pushed, push = now + std::chrono::milliseconds{1};
            if (now > limit) {
                std::printf("HANGS: label %u of queue %u does not come, %u have; handed in %u\n", need.number, need.queue, guest.labels_come(need.queue), last);
                std::fflush(stdout), guest.drain(1000), TellThreads();
                End(Hangs);
            }
            YieldProcessor();
        }
        waited += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    const u64 draws_before = guest.draws();
    Sampler sampler;
    u32 picture = 0;
    const auto began = Clock::now();
    auto from_20 = began; ///< the 20th picture was handed in
    double slowed_then = 0, slowed_here = 0; ///< RYTY_REPLAY_SLOW, ms
    static const double slow_us = [] { const char* const env = std::getenv("RYTY_REPLAY_SLOW"); return env && env[0] == 'p' && env[1] == ',' ? std::atof(env + 2) : 0.0; }();
    const auto slow = [&] {
        if (slow_us <= 0) return;
        const auto from = Clock::now();
        while (std::chrono::duration<double, std::micro>(Clock::now() - from).count() < slow_us) YieldProcessor();
        slowed_here += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    std::map<std::string, double> work_before;
    std::map<std::array<u64, 4>, std::pair<double, u32>> who; ///< by place (4 KB), queue, and how many pictures ago it was used: what was waited for
    double waited_jobs = 0, waited_flips = 0;
    u64 own_words = 0, held_up = 0;
    // The game has more than ten threads that write; here a second one does what goes to the side, once it may be written.
    std::atomic<u64> came_to{0};  ///< the player is at this step
    std::atomic<u64> side_done{0};
    std::jthread writes_aside{[&](std::stop_token stop) {
        SetThreadDescription(GetCurrentThread(), L"replay:Side");
        for (u64 i = 0; i < side.size(); ++i) {
            const auto& step = g_tape.steps[side[i]];
            for (u32 spins = 0; came_to.load(std::memory_order_acquire) <= side[i] || (waits_on && !std::ranges::all_of(g_tape.needs[step.number], [&](const auto& need) { return come(need); }));) {
                if (stop.stop_requested()) return;
                if (++spins & 63) {
                    YieldProcessor();
                } else {
                    SwitchToThread();
                }
            }
            const u32* const words = g_tape.words.data() + step.at;
            const u64 address = words[0] | u64{words[1]} << 32;
            for (u64 of = 0; of < step.count; ++of) Word(address + of * 4) = words[2 + of];
            side_done.store(i + 1, std::memory_order_release);
        }
    }};
    // RYTY_REPLAY_BLOCKS: what happens in that picture and the next, told once all is through.
    std::vector<std::string> diary;
    const u32 told = [] { const char* const at = std::getenv("RYTY_REPLAY_BLOCKS"); return at ? u32(std::atoi(at)) : ~0u; }();
    const auto tell = [&]<typename... Args>(const char* format, Args... args) {
        if (picture < told || picture > told + 1) return;
        std::array<char, 256> line{};
        const int at = std::snprintf(line.data(), line.size(), "diary %u %.2f ", picture, std::chrono::duration<double, std::milli>(Clock::now() - began).count());
        std::snprintf(line.data() + at, line.size() - at, format, args...);
        diary.emplace_back(line.data());
    };
    u64 side_wanted = 0;
    /// What submission `next` uses has to be there.
    const auto bring_in = [&](u32 next, u64 index) {
        came_to.store(index + 1, std::memory_order_release);
        while (side_wanted < side.size() && g_tape.steps[side[side_wanted]].until <= next) ++side_wanted;
        if (side_done.load(std::memory_order_acquire) >= side_wanted) return;
        ++held_up;
        while (true) {
            const u64 at = side_done.load(std::memory_order_acquire);
            if (at >= side_wanted) return;
            const auto& one = g_tape.steps[side[at]];
            const u64 address = g_tape.words[one.at] | u64{g_tape.words[one.at + 1]} << 32;
            for (const auto& need : g_tape.needs[one.number]) {
                const double before = waited;
                wait_label(need);
                if (waited == before) continue;
                tell("waited %.2f for %#llx, %u words, from %u, queue %u submission %u, before submission %u", waited - before, address, u32(one.count), one.from, need.queue, need.submission, next);
                auto& [ms, times_here] = who[{address >> 12, need.queue, 0, one.from | 16}];
                ms += waited - before, ++times_here;
            }
            YieldProcessor();
        }
    };
    std::array<double, 7> spent{}; ///< by Tape::Do, from the 20th picture on
    double waited_then = 0, made_then = 0;
    // While it was recorded the game got to know that a picture's drawing was through only once it had handed in the next one (Complete in
    // gt7_late_frames.cpp). So what it wrote before that did not wait for this drawing: new raindrops go where the drawing does not
    // look. What lies in the card's own pages and is used again may be the card's own, that waits as it did.
    bool drawn = false; ///< this picture's drawing is handed in
    u32 drawing_before = 0;
    u64 not_waited = 0;
    // RYTY_REPLAY_STRICT, to find what spoils a picture: 1: a word that may be the card's own is waited for, too; 2: so is every drawing; 4: no drawing waits for the jobs before it; 8: a job waits only for those whose results it uses; 16: nothing is written before a drawing is decoded;
    // 32: spray and rain are what the recording has, too.
    // 25 unless it is given. 1: a job that goes on from what it wrote last would find it written already, and go on from there. 8: the
    // game hands in many of its jobs without waiting; were each to wait for all before it, a picture took 20 ms.
    const u32 strict = [] { const char* const env = std::getenv("RYTY_REPLAY_STRICT"); return env ? u32(std::atoi(env)) : 25u; }();
    const auto not_known = [&](const Tape::Step& step, const Tape::Need& need) {
        if (strict & 2) return false;
        // Only there: of other things the game has a single copy, and waits for the label behind what draws with it (0x10a9d32d00: the trees).
        const u64 address = g_tape.words[step.at] | u64{g_tape.words[step.at + 1]} << 32;
        if (!(address >= kFrameMemory && address < kFrameMemoryEnd) && !(address >= kRain && address < kRainEnd)) return false;
        const u32 back = drawn ? 1 : 2; // the drawing not known of is this picture's, or the last one's
        const u32 before = picture < back ? 0 : g_tape.labels[picture - back][0];
        const u32 from = step.from & 7;
        return need.queue == 0 && need.number > before && (from == 1 || step.until == 0);
    };
    /// Until the command thread has read the drawing handed in last: all of it, or as much as it can without the jobs behind it.
    const auto wait_decoded = [&](bool all) {
        const auto drawn_to = std::ranges::find(g_tape.through, drawing_before, [](const auto& entry) { return entry.first; });
        if (drawing_before == 0 || drawn_to == g_tape.through.end()) return;
        const auto first = g_tape.by_itself.find(drawing_before);
        const u64 to = all || first == g_tape.by_itself.end() ? drawn_to->second[0] : first->second;
        const Waiting waiting{waits_now[0], Decoder, 0, 0};
        const auto from = Clock::now();
        while (guest.progress(0) < to && Clock::now() - from < std::chrono::milliseconds{options.limit_ms}) YieldProcessor();
        waited_flips += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    const auto wait_jobs = [&](u32 submission, u32 unless) {
        const auto jobs = g_tape.before_drawing.find(submission);
        if (jobs == g_tape.before_drawing.end()) return;
        const double before = waited;
        // A drawing for all jobs before it, a job for those whose results it uses.
        const auto& its = strict & unless ? needed[submission] : jobs->second;
        for (u32 queue = 1; queue < 64; ++queue) {
            if (const u32 number = std::min(its[queue], jobs->second[queue]); number != 0) wait_label({queue, number, ~0u});
        }
        waited_jobs += waited - before;
    };
    // What the card may have left other than in the careful run, and the game has written since: right before what reads it.
    std::map<u32, std::vector<std::pair<u64, u32>>> left;
    if (const char* const env = std::getenv("RYTY_REPLAY_LEFT"); !env || *env != '0') {
        const u64* all_left = nullptr;
        for (u64 i = 0, count = guest.left(&all_left); i < count; ++i) left[u32(all_left[i * 3])].emplace_back(all_left[i * 3 + 1], u32(all_left[i * 3 + 2]));
    }
    u64 left_known = 0, left_other = 0;
    const auto lay_left = [&](u32 submission) {
        const auto its = left.find(submission);
        if (its == left.end()) return;
        left_known += its->second.size();
        for (const auto& [address, value] : its->second) {
            if (Word(address) == value) continue;
            if (++left_other <= 40 && told != ~0u) std::fprintf(stderr, "[left] submission %u: %llx was %08x and is %08x\n", submission, address, Word(address), value);
            Word(address) = value;
        }
    };
    // GT7 shows a picture from its submit thread, once all of its drawing is decoded, while the next one is being built: the player goes on.
    struct Show {
        s32 buffer;
        u32 number;
        u64 decoded; ///< the graphics queue is here
    };
    std::vector<Show> shows;
    shows.reserve(std::ranges::count(g_tape.steps, Tape::Do::Flip, &Tape::Step::what)); // (it stays where it is: the other thread reads it)
    std::atomic<size_t> shows_asked{0}, shows_done{0};
    static const bool aside = [] { const char* const env = std::getenv("RYTY_REPLAY_SHOW"); return !env || *env != '0'; }();
    std::jthread shower{[&](std::stop_token stop) {
        SetThreadDescription(GetCurrentThread(), L"replay:Show");
        for (size_t i = 0;; ++i) {
            while (shows_asked.load(std::memory_order_acquire) <= i || guest.progress(0) < shows[i].decoded) {
                if (stop.stop_requested()) return;
                std::this_thread::yield();
            }
            guest.flip(guest.handle, shows[i].buffer, 5, shows[i].number);
            shows_done.store(i + 1, std::memory_order_release);
        }
    }};
    auto last_at = Clock::now();
    u32 last_kind = 0;
    bool stopped = false;
    // Several players: the others, and what this one waits for before each of its steps.
    struct alignas(64) Position {
        std::atomic<u32> at{0}; ///< all of its steps before this one are done
    };
    std::array<Position, Shares::kPlayers> positions;
    std::atomic<u32> gates_open{0};
    std::atomic<bool> all_stop{false};
    std::array<std::array<double, 4>, Shares::kPlayers> theirs{}; ///< ms: for another player, for a drawing, for labels, all of it
    const auto wait_until = [&](u32 player, u32 kind, const char* what, u64 number, const auto& ready, u32 whom = 0) {
        if (ready()) return;
        const Waiting waiting{waits_now[player], kind == 0 ? Another : kind == 1 ? Drawing : whom == 0 ? Recorder : Label, whom, number};
        const auto from = Clock::now();
        const auto limit = from + std::chrono::milliseconds{options.limit_ms};
        auto push = from + std::chrono::microseconds{500};
        for (u32 spins = 0; !ready() && !all_stop.load(std::memory_order_relaxed); ++spins) {
            if ((spins & 63) == 63) {
                const auto now = Clock::now();
                if (player == 0) look();
                if (kind == 2 && now > push) guest.hand_in(), push = now + std::chrono::milliseconds{1};
                if (now > limit) {
                    std::printf("HANGS: player %u waits for %s %llu; the players are at", player, what, number);
                    for (u32 of = 0; of < shares.count; ++of) std::printf(" %u", positions[of].at.load());
                    std::printf("; drawings %u, the recorder at %u, the card at %u\n", gates_open.load(), guest.made(), guest.through());
                    std::fflush(stdout), guest.drain(1000), TellThreads();
                    End(Hangs);
                }
                if (now - from > std::chrono::microseconds{50}) SwitchToThread();
            }
            YieldProcessor();
        }
        theirs[player][kind] += std::chrono::duration<double, std::milli>(Clock::now() - from).count();
    };
    const auto before_step = [&](u32 player, u32 index) {
        wait_until(player, 1, "drawing", shares.gates[index], [&] { return gates_open.load(std::memory_order_acquire) >= shares.gates[index]; });
        for (u32 at = shares.hangs_at[index]; at != 0 && shares.hangs[at][0] != ~0u; ++at) {
            const auto [other, step] = shares.hangs[at];
            wait_until(player, 0, "step", step, [&] { return positions[other].at.load(std::memory_order_acquire) >= step; }, other);
        }
    };
    static const bool watched = std::getenv("RYTY_REPLAY_CHAIN") != nullptr;
    std::array<u32, Shares::kPlayers> queue_of{}; // (99: what the drawing uses, or nobody)
    queue_of.fill(99);
    for (const auto& step : g_tape.steps) if (several && step.what == Tape::Do::DingDong) queue_of[shares.owner[&step - g_tape.steps.data()]] = step.queue;
    const auto their_write = [&](u32 player, u32 index) {
        const auto& step = g_tape.steps[index];
        const u32* const words = g_tape.words.data() + step.at;
        const u64 address = words[0] | u64{words[1]} << 32;
        if (step.made != 0) wait_until(player, 2, "the recorder at", step.made, [&] { return guest.made() >= step.made; });
        if (step.own && !(strict & 32) && ((address >= kSpray && address < kSprayEnd) || (address >= kRain && address < kRainEnd))) return;
        const bool drawn_then = shares.gates[index] > shares.pictures[index]; // this picture's drawing is before it
        if (watched) writes_now[player].store(address | u64(step.from & 15) << 56, std::memory_order_relaxed);
        for (const auto& need : g_tape.needs[step.number]) {
            // As not_known: what the game wrote before it knew of a drawing's end.
            if (!(strict & 2) && need.queue == 0 && ((address >= kFrameMemory && address < kFrameMemoryEnd) || (address >= kRain && address < kRainEnd))) {
                const u32 back = drawn_then ? 1 : 2, picture_then = shares.pictures[index];
                const u32 known = picture_then < back ? 0 : g_tape.labels[picture_then - back][0];
                if (need.number > known && ((step.from & 7) == 1 || step.until == 0)) continue;
            }
            if (step.until == ~0u - 1 && need.queue == 0) continue; // nobody uses it any more
            // GT7 takes a free block of its work memory for a job, and never waits for a certain one. The tape has the blocks it took then, so here another
            // queue's job may still have it. What the renderer has recorded it has copied: until then, not until the card is through.
            // RYTY_REPLAY_RECORDED: 0 no such place, 1 the work memory under other queues' jobs, 2 and what a drawing has used, elsewhere too;
            // 3 as 2, but not waited for at all: wrong pictures, a what-if for the pace.
            static const u32 recorded = [] { const char* const env = std::getenv("RYTY_REPLAY_RECORDED"); return env && *env ? u32(std::strtoul(env, nullptr, 10)) : 0u; }();
            const bool heap = address >= kJobHeap && address < kJobHeapEnd;
            if (need.submission != ~0u && ((recorded >= 1 && heap && need.queue != queue_of[player]) || (recorded >= 2 && need.queue == 0))) {
                if (recorded < 3) wait_until(player, 2, "the recorder at", need.submission, [&] { return guest.made() >= need.submission; });
                continue;
            }
            wait_until(player, 2, "a label of queue", need.queue, [&] { return come(need); }, need.queue == 0 ? 64 : need.queue);
        }
        for (u64 i = 0; i < step.count; ++i) Word(address + i * 4) = words[2 + i];
    };
    const auto their_jobs = [&](u32 player, u32 submission, u32 unless) {
        const auto jobs = g_tape.before_drawing.find(submission);
        if (jobs == g_tape.before_drawing.end()) return;
        const auto& its = strict & unless ? needed[submission] : jobs->second;
        for (u32 queue = 1; queue < 64; ++queue) {
            const Tape::Need need{queue, std::min(its[queue], jobs->second[queue]), ~0u};
            if (need.number != 0) wait_until(player, 2, "a job of queue", queue, [&] { return come(need); }, queue);
        }
    };
    const auto their_left = [&](u32 submission) {
        if (const auto its = left.find(submission); its != left.end()) {
            for (const auto& [address, value] : its->second) if (Word(address) != value) Word(address) = value;
        }
    };
    // RYTY_REPLAY_CHAIN=1: every 50 us, what the drawing's player hangs on in the end: through all who wait for one another down to the
    // one that works, or to what the renderer has not answered yet.
    std::map<std::pair<bool, std::string>, u32> chain;
    u32 chain_looks = 0;
    std::atomic<bool> drawing_in{false}, chain_on{false};
    std::jthread watcher;
    if (const char* const env = std::getenv("RYTY_REPLAY_CHAIN"); several && env && *env == '1') {
        watcher = std::jthread{[&](std::stop_token stop) {
            for (auto next = Clock::now(); !stop.stop_requested(); next += std::chrono::microseconds{50}) {
                while (Clock::now() < next) YieldProcessor();
                if (!chain_on.load(std::memory_order_relaxed)) continue;
                u32 who = 0;
                std::string what = "goes round";
                for (u32 depth = 0; depth < 12; ++depth) {
                    const u64 now = waits_now[who].load(std::memory_order_acquire);
                    const u32 whom = u32(now >> 32) & 0xffffff;
                    if (now >> 56 == Another) {
                        who = whom;
                        continue;
                    }
                    what = now >> 56 == Works ? "player " + std::to_string(who) + " works" : now >> 56 == Drawing ? "player " + std::to_string(who) + " waits for a drawing's turn"
                           : now >> 56 == Recorder ? "the recorder" : now >> 56 == Label ? (whom == 64 ? "a label of the drawing" : "an answer of queue " + std::to_string(whom))
                           : now >> 56 == Card ? "the card, the drawing before" : "the decoder, the drawing";
                    if (who != 0 && now >> 56 == Label) {
                        const u64 at = writes_now[who].load(std::memory_order_relaxed);
                        char text[96];
                        std::snprintf(text, sizeof(text), " (the player of queue %u, %s %llx, kind %u)", queue_of[who], at ? "before it writes at" : "before it hands a job in", (unsigned long long)(at & 0xffffffffff0000), u32(at >> 56));
                        what += text;
                    }
                    break;
                }
                ++chain[{drawing_in.load(std::memory_order_relaxed), what}], ++chain_looks;
            }
        }};
    }
    std::vector<std::jthread> players;
    for (u32 player = 1; several && player < shares.count; ++player) {
        players.emplace_back([&, player] {
            SetThreadDescription(GetCurrentThread(), (L"replay:Player" + std::to_wstring(player)).c_str());
            const auto from = Clock::now();
            for (const u32 index : shares.steps[player]) {
                positions[player].at.store(index, std::memory_order_release);
                before_step(player, index);
                if (all_stop.load(std::memory_order_relaxed)) break;
                const auto& step = g_tape.steps[index];
                if (step.what == Tape::Do::Write) {
                    their_write(player, index);
                } else if (step.what == Tape::Do::DingDong) {
                    writes_now[player].store(0, std::memory_order_relaxed);
                    their_jobs(player, step.number, 8), their_left(step.number), guest.handed(step.queue), guest.ding_dong(step.queue, u32(step.count));
                }
            }
            positions[player].at.store(~0u, std::memory_order_release);
            theirs[player][3] = std::chrono::duration<double, std::milli>(Clock::now() - from).count();
        });
    }
    size_t mine = 0;
    for (u64 index = 0; index < g_tape.steps.size() && !stopped; ++index) {
        if (several) {
            if (mine == shares.steps[0].size()) break;
            index = shares.steps[0][mine++];
            positions[0].at.store(u32(index), std::memory_order_release);
            before_step(0, u32(index));
            if (g_tape.steps[index].what == Tape::Do::Write) {
                their_write(0, u32(index));
                continue;
            }
        }
        const auto& step = g_tape.steps[index];
        const u32* const words = g_tape.words.data() + step.at;
        if ((index & 255) == 0) came_to.store(index, std::memory_order_release);
        if (u32(step.what) != last_kind) {
            const auto now = Clock::now();
            spent[last_kind] += std::chrono::duration<double, std::milli>(now - last_at).count(), last_at = now, last_kind = u32(step.what);
        }
        switch (step.what) {
        case Tape::Do::Write: {
            const u64 address = words[0] | u64{words[1]} << 32;
            wait_for(step.made, waited_made, guest.made);
            if (step.until != 0) break; // on the side
            // Spray and rain go on by themselves: jobs work each picture's drops out from the last one's. What they have just written is
            // not waited for to write it again. (So a flight's drops are its own; the game's new ones still come.)
            if (step.own && !(strict & 32) && ((address >= kSpray && address < kSprayEnd) || (address >= kRain && address < kRainEnd))) {
                own_words += step.count;
                break;
            }
            if (step.number != 0 && step.number != last_need) {
                for (const auto& need : g_tape.needs[step.number]) {
                    if (not_known(step, need) || (step.own && !(strict & 1) && need.queue != 0 && need.submission == step.made_in)) {
                        ++not_waited;
                        continue;
                    }
                    const double before = waited;
                    wait_label(need);
                    if (waited == before) continue;
                    const u32 there_before = Word(address);
                    tell("waited %.2f for %#llx, %u words, from %u, queue %u submission %u, after submission %u; there is %08x now, %08x comes", waited - before, address, u32(step.count), step.from, need.queue, need.submission, last, there_before, words[2]);
                    u32 of = 0; // the picture the label is in
                    while (of < g_tape.labels.size() && g_tape.labels[of][need.queue] < need.number) ++of;
                    auto& [ms, times_here] = who[{address >> 12, need.queue, picture - std::min(of, picture), step.from}];
                    ms += waited - before, ++times_here;
                }
                last_need = std::ranges::any_of(g_tape.needs[step.number], [&](const auto& need) { return step.own || not_known(step, need); }) ? 0 : step.number;
            }
            for (u64 i = 0; i < step.count; ++i) Word(address + i * 4) = words[2 + i];
            break;
        }
        case Tape::Do::Signals: {
            RytyReplay::SignalState now;
            std::memcpy(&now, words, sizeof(now));
            set_signals(now);
            break;
        }
        case Tape::Do::Submit: {
            if (first_in.size() == ends.size()) first_in.push_back(Clock::now());
            slow(), look(), bring_in(step.number, index), wait_jobs(step.number, 4), lay_left(step.number);
            tell("the drawing, submission %u; the card is at %u, the recorder at %u", step.number, guest.through(), guest.made());
            const u32 count = u32(step.count);
            std::vector<const u32*> draws(count), constants(count);
            std::vector<u32> draw_bytes(count), constant_bytes(count);
            for (u32 i = 0; i < count; ++i) {
                RytyReplay::Pair pair;
                std::memcpy(&pair, words + i * sizeof(pair) / 4, sizeof(pair));
                draws[i] = reinterpret_cast<const u32*>(pair.draws), constants[i] = reinterpret_cast<const u32*>(pair.constants);
                draw_bytes[i] = pair.draw_bytes, constant_bytes[i] = pair.constant_bytes;
            }
            if (guest.submit(count, draws.data(), draw_bytes.data(), constants.data(), constant_bytes.data()) != 0) Fail("a submission");
            g_frame_memory.Compare(picture, index);
            if (told != ~0u) std::fprintf(stderr, "[flight] picture %u, its drawing is submission %u; the recorder is at %u, the card at %u\n", picture, step.number, guest.made(), guest.through());
            last = step.number, drawn = true, last_need = 0, drawing_in = true;
            // As GT7's submit thread: with this drawing handed in it waits for the one before, and only then is the picture after this
            // one built, in that one's memory (Complete in gt7_late_frames.cpp). What the decoder reads there is in no note of ours.
            wait_for(std::exchange(drawing_before, step.number), waited_pace, guest.through);
            // (With several players the jobs the decoder stands at come from the others.)
            if (strict & 16) wait_decoded(false);
            if (several) gates_open.fetch_add(1, std::memory_order_acq_rel);
            break;
        }
        case Tape::Do::DingDong: slow(), bring_in(step.number, index), wait_jobs(step.number, 8), lay_left(step.number), tell("queue %u, submission %u; the card is at %u, the recorder at %u", step.queue, step.number, guest.through(), guest.made()), guest.handed(step.queue), guest.ding_dong(step.queue, u32(step.count)), last = step.number; break;
        case Tape::Do::SubmitDone: guest.submit_done(); break;
        case Tape::Do::Flip:
            // The game shows a picture once it has heard of its drawing's end, and that it hears when all of it is decoded
            // (Gt7LateFrames::EndsAtDecode). Shown before, the last of it was missing: the display with the speed and the map.
            if (aside) {
                const auto drawn_to = std::ranges::find(g_tape.through, drawing_before, [](const auto& entry) { return entry.first; });
                shows.push_back({s32(step.queue), step.number, drawn_to == g_tape.through.end() ? 0 : drawn_to->second[0]});
                shows_asked.store(shows.size(), std::memory_order_release);
                break;
            }
            wait_decoded(true);
            guest.flip(guest.handle, s32(step.queue), 5, step.number); break;
        case Tape::Do::Picture: // its end
            drawn = false, drawing_in = false, chain_on = picture >= 20;
            ends.push_back(last), handed_in.push_back(Clock::now());
            if (first_in.size() < ends.size()) first_in.push_back(Clock::now());
            if (ends.size() > options.flight) wait_for(ends[ends.size() - 1 - options.flight], waited_pace, guest.through);
            look();
            if (picture == 19 && guest.profile) guest.profile(0);
            if (++picture == 20) slowed_then = guest.slowed() + slowed_here, guest.times(nullptr, 1), guest.answers(nullptr, 1), from_20 = Clock::now(), work_before = ThreadWork(), sampler.Begin(), who.clear(), spent = {}, waited_then = waited, made_then = waited_made; // (what the first ones wait for is their own)
            stopped = StoppedAt::Wanted() != 0 && picture == StoppedAt::Wanted();
            break;
        }
    }
    positions[0].at.store(~0u, std::memory_order_release);
    if (guest.profile) std::printf("the speed profile of %u pictures is written: %d\n", picture - 20, guest.profile(1));
    if (stopped) all_stop.store(true);
    players.clear(); // (joins them)
    chain_on = false, watcher = {};
    if (chain_looks != 0) {
        const double each = std::chrono::duration<double, std::milli>(Clock::now() - from_20).count() / std::max(1u, picture - 20) / chain_looks;
        std::vector<std::pair<std::pair<bool, std::string>, u32>> its{chain.begin(), chain.end()};
        std::ranges::sort(its, [](const auto& a, const auto& b) { return a.second > b.second; });
        for (const auto& [what, count] : its) if (count * each >= 0.02) std::printf("chain: %.2f ms a picture, %s its drawing is in: %s\n", count * each, what.first ? "after" : "before", what.second.c_str());
    }
    if (several && !stopped) {
        std::printf("players, ms a picture (for another player | for a drawing | for answers | all):");
        for (u32 player = 0; player < shares.count; ++player) std::printf(" %u: %.1f | %.1f | %.1f | %.1f;", player, theirs[player][0] / picture, theirs[player][1] / picture, theirs[player][2] / picture, theirs[player][3] / picture);
        std::printf("\n");
    }
    if (stopped) {
        wait_for(last, waited_pace, guest.through);
        if (guest.drain(options.limit_ms) != 0) Fail("the flight does not end");
        g_stopped.Compare(guest);
        std::fflush(stdout);
        End(Equal);
    }
    bring_in(~0u, g_tape.steps.size());
    std::printf("%zu writes were put aside, %llu times they held a submission up; %llu did not wait for a drawing the game did not know to be through\n", side.size(), held_up, not_waited);
    const auto handed = Clock::now();
    wait_for(g_tape.submission, waited_pace, guest.through), look();
    for (const auto limit = Clock::now() + std::chrono::milliseconds{options.limit_ms}; shows_done.load(std::memory_order_acquire) < shows.size() && Clock::now() < limit;) YieldProcessor();
    if (shows_done.load() != shows.size()) std::printf("%zu pictures were never shown\n", shows.size() - shows_done.load());
    const double all = std::chrono::duration<double, std::milli>(Clock::now() - began).count();
    for (size_t i = 1; i < done.size(); ++i) times.push_back(std::chrono::duration<double, std::milli>(done[i] - done[i - 1]).count());
    std::printf("flight: %u pictures in %.0f ms, %.2f ms a picture; %llu waits, %.2f ms a picture for memory in use, %.2f ms for the picture %u before; handed in %llu times; the last left %.1f ms before the end\n",
                picture, all, all / picture, waits, waited / picture, waited_pace / picture, options.flight, pushed, std::chrono::duration<double, std::milli>(began + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double, std::milli>(all)) - handed).count());
    std::vector<std::pair<double, std::array<u64, 4>>> longest;
    for (const auto& [place, sum] : who) longest.emplace_back(sum.first, place);
    std::ranges::sort(longest, std::greater{});
    // The same by queue and by what the memory is.
    std::map<std::pair<u64, std::string>, std::pair<double, u32>> kinds;
    for (const auto& [place, sum] : who) {
        const u64 at = place[0] << 12;
        const char* const what = at >= kFrameMemory && at < kFrameMemoryEnd ? "a picture's data" : at >= kJobHeap && at < kJobHeapEnd ? "the job heap" : at >= kRain && at < kRainEnd ? "the rain's" : at >= kSpray && at < kSprayEnd ? "the spray's" : "else";
        auto& of_kind = kinds[{place[1], what}];
        of_kind.first += sum.first, of_kind.second += sum.second;
    }
    std::vector<std::pair<double, std::string>> told_kinds;
    for (const auto& [kind, sum] : kinds) told_kinds.emplace_back(sum.first / (picture > 20 ? picture - 20 : picture), "queue " + std::to_string(kind.first) + ", " + kind.second + ", " + std::to_string(sum.second) + " times");
    std::ranges::sort(told_kinds, std::greater{});
    for (size_t i = 0; i < std::min<size_t>(told_kinds.size(), 16); ++i) std::printf("waits: %.2f ms a picture for %s\n", told_kinds[i].first, told_kinds[i].second.c_str());
    for (size_t i = 0; i < std::min<size_t>(longest.size(), 24); ++i) {
        const auto& [ms, place] = longest[i];
        std::printf("  waited %.2f ms a picture, %u times, to write at %#llx, for queue %llu, %llu pictures ago, from %llu\n", ms / (picture > 20 ? picture - 20 : picture), who[place].second, place[0] << 12, place[1], place[2], place[3]);
    }
    std::printf("%.2f ms a picture waited for a drawing to be decoded\n", waited_flips / picture);
    std::printf("drawings and jobs waited %.2f ms a picture for the jobs before them\n", waited_jobs / picture);
    std::printf("%.1f KB a picture were read where the card had written for an earlier one; %llu words of it were other here and put right\n", double(left_known) / 256 / picture, left_other);
    std::printf("%.1f KB a picture of spray and rain were left to the card\n", double(own_words) / 256 / picture);
    for (const auto& line : diary) std::printf("%s\n", line.c_str());
    if (picture > 24) { // who had work all the time sets the pace
        std::array<double, 18> now{};
        guest.times(now.data(), 0);
        const double of = picture - 20, span = std::chrono::duration<double, std::milli>(Clock::now() - from_20).count() / of;
        std::printf("pace: %.2f ms a picture from the 20th on\n", span);
        if (const double more = guest.slowed() + slowed_here - slowed_then; more > 0) std::printf("pace: one stage was slowed by %.2f ms a picture\n", more / of);
        for (u32 queue = 0; queue < 2 && now[queue * 5 + 1] > 0; ++queue) {
            const double* const its = now.data() + queue * 5;
            std::printf("pace: the card's %s queue: at work %.2f ms a picture, %.0f %% of the time; %.1f lists; nothing to do %.2f ms in gaps under 0.1 ms, %.2f in longer ones\n", queue ? "compute" : "drawing", its[0] / of,
                        its[0] * 100 / its[1], its[2] / of, its[3] / of, its[4] / of);
        }
        const double* const w = now.data() + 10;
        std::printf("pace: the main recorder waited %.2f ms a picture for draws (%.2f in a shared pass, %.2f for the others at its end, %.2f alone in one); all of them %.2f for room in the ring\n", (w[0] + w[1] + w[3]) / of, w[1] / of, w[2] / of, w[3] / of,
                    w[4] / of);
        std::array<double, 256> answers{};
        guest.answers(answers.data(), 0);
        for (u32 queue = 1; queue < 64; ++queue) {
            const double* const its = answers.data() + queue * 4;
            if (its[0] >= of * 0.5) std::printf("answer of queue %u: %.1f a picture; %.2f ms each: %.2f to the decoder, %.2f to the recorder, %.2f until it has come\n", queue, its[0] / of, its[1] + its[2] + its[3], its[1], its[2], its[3]);
        }
        std::fflush(stdout), guest.went(of);
        std::printf("pace: the Vulkan thread waited %.2f ms a picture for commands, %.2f for a chunk; the command thread %.2f for the recorder\n", w[5] / of, w[6] / of, w[7] / of);
    }
    std::printf("%.0f draws a picture\n", double(guest.draws() - draws_before) / picture);
    std::printf("the recorder was waited for %llu times, %.2f ms a picture\n", waits_made, waited_made / picture);
    // Each picture's way: where a flight is slower than the game it shows which part of it is.
    if (picture > 24) {
        const double of = picture - 20;
        std::printf("way of the game's part, ms a picture: writes %.2f (of it waiting for the card %.2f, for the recorder %.2f), graphics handed in %.2f, jobs %.2f, submit done %.2f, flip %.2f\n", spent[0] / of,
                    (waited - waited_then) / of, (waited_made - made_then) / of, spent[2] / of, spent[3] / of, spent[4] / of, spent[5] / of);
        const auto ms = [&](Clock::time_point at) { return std::chrono::duration<double, std::milli>(at - began).count(); };
        std::array<std::vector<double>, 4> parts;
        std::printf("way of a picture (ms): first submission | the last after it | recorded after that | the card through after that | since the one before was through\n");
        for (size_t i = 20; i < std::min(done.size(), recorded.size()); ++i) {
            const std::array<double, 4> now{ms(handed_in[i]) - ms(first_in[i]), ms(recorded[i]) - ms(handed_in[i]), ms(done[i]) - ms(recorded[i]), ms(done[i]) - ms(done[i - 1])};
            for (size_t of = 0; of < now.size(); ++of) parts[of].push_back(now[of]);
            std::printf("way %zu: %.1f | %.1f | %.1f | %.1f | %.1f\n", i, ms(first_in[i]), now[0], now[1], now[2], now[3]);
        }
        for (auto& part : parts) std::ranges::sort(part);
        std::printf("way, the middle one of each from picture 20 on: %.1f | %.1f | %.1f | %.1f\n", parts[0][parts[0].size() / 2], parts[1][parts[1].size() / 2], parts[2][parts[2].size() / 2], parts[3][parts[3].size() / 2]);
    }
    if (picture > 40) {        std::vector<std::pair<double, std::string>> threads;
        for (const auto& [name, ms] : ThreadWork()) threads.emplace_back((ms - work_before[name]) / (picture - 20), name);
        std::ranges::sort(threads, std::greater{});
        std::printf("work a picture:");
        for (size_t i = 0; i < std::min<size_t>(threads.size(), 8); ++i) std::printf(" %s %.2f ms,", threads[i].second.c_str(), threads[i].first);
        std::printf("\n");
    }
    return times;
}
