#pragma once

#include "common/types.h"

#include <array>
#include <cmath>
#include <cstring>
#include <string_view>
#include <algorithm>
#include <vector>

namespace hft {

// Caller owns one ledger per logical account. Only the trade event consumer
// inserts/queries it; a reconnect must not clear it.
class TradeLedger {
public:
    enum class Result { New, Duplicate, Uncertain, Conflict, Full, Invalid };
    static constexpr size_t kDefaultCapacity = 250000;

    class Ticket {
    public:
        const Result result;
    private:
        friend class TradeLedger;
        Ticket(Result r, size_t i = 0) : result(r), index_(i) {}
        size_t index_;
    };

    explicit TradeLedger(size_t limit = kDefaultCapacity)
        : limit_((std::min)(limit, kDefaultCapacity)) {}

    // Do this before the consumer starts. Touch resident entries and their
    // indices off the fill path; retain them across reconnects (no reset).
    void prepare(size_t expected = 65536) {
        expected = (std::min)(expected, limit_);
        if (expected == 0) return;
        if (expected > entries_.size()) entries_.resize(expected);
        size_t slot_count = 128;
        while (expected > slot_count * 3 / 4) slot_count *= 2;
        if (slot_count > slots_.size()) reindex(slot_count);
    }

    Result classify(const TradeInfo& trade) const {
        Key key{};
        if (!make_key(trade, key)) return Result::Invalid;
        if (slots_.empty()) return Result::New;
        const auto entry = slots_[find_slot(key, hash(key))];
        return entry ? compare(entries_[entry - 1], trade) : Result::New;
    }

    // Single lookup on the normal path. The ticket addresses an index, not
    // a pointer into the vector: table growth does not invalidate it.
    Ticket reserve_fill(const TradeInfo& trade) {
        Key key{};
        if (!make_key(trade, key)) return Ticket(Result::Invalid);
        const auto h = hash(key);
        if (slots_.empty()) {
            if (limit_ == 0) return Ticket(Result::Full);
            reindex(128);
        }
        auto slot = find_slot(key, h);
        if (const auto entry = slots_[slot])
            return Ticket(compare(entries_[entry - 1], trade));
        if (used_ >= limit_) return Ticket(Result::Full);
        if (used_ + 1 > slots_.size() * 3 / 4) {
            reindex(slots_.size() * 2);
            slot = find_slot(key, h);
        }
        if (used_ == entries_.size())
            entries_.resize((std::min)(limit_, (std::max)(size_t{128}, used_ * 2)));
        const auto idx = used_++;
        entries_[idx] = Entry{key, h, payload_of(trade), false};
        slots_[slot] = static_cast<uint32_t>(idx + 1);
        return Ticket(Result::New, idx);
    }

    void mark_applied(const Ticket& ticket) noexcept {
        if (ticket.result == Result::New && ticket.index_ < used_)
            entries_[ticket.index_].applied = true;
    }

    template <size_t N>
    static std::string_view field(const char (&in)[N]) noexcept {
        const auto* end = static_cast<const char*>(std::memchr(in, 0, N));
        if (!end) return {};
        const char* start = in;
        while (start < end && *start == ' ') ++start;
        while (end > start && end[-1] == ' ') --end;
        return {start, static_cast<size_t>(end - start)};
    }

    // For in-memory publish / persistence use the same normalized identity.
    static void normalize(TradeInfo& trade) noexcept {
        normalize_field(trade.trade_id);
        normalize_field(trade.exchange_id);
        normalize_field(trade.trading_day);
        normalize_field(trade.order_sys_id);
        normalize_field(trade.instrument_id);
    }

private:
    struct Key {
        std::array<char, 8> exchange{};
        std::array<char, 9> day{};
        std::array<char, 24> id{};
        bool simulated = false;
        bool operator==(const Key& rhs) const noexcept {
            return simulated == rhs.simulated && exchange == rhs.exchange &&
                   day == rhs.day && id == rhs.id;
        }
    };
    static uint64_t word(const char* p) noexcept {
        uint64_t w;
        std::memcpy(&w, p, sizeof(w));
        return w;
    }
    static uint64_t mix(uint64_t h) noexcept {
        h = (h ^ (h >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        h = (h ^ (h >> 27)) * UINT64_C(0x94d049bb133111eb);
        return h ^ (h >> 31);
    }
    static uint64_t hash(const Key& k) noexcept {
        const uint64_t prefix = word(k.exchange.data()) ^ mix(word(k.day.data()));
        const auto* id = k.id.data();
        return mix(prefix ^ (k.simulated ? UINT64_C(0x88f7e62a) : 0) ^
            word(id) ^ mix(word(id + 8) ^ mix(word(id + 16))));
    }
    struct Payload {
        std::array<char, 24> instrument{};
        std::array<char, 32> order_sys{};
        Direction direction{};
        Offset offset{};
        double price = 0;
        int volume = 0;
        bool operator==(const Payload& rhs) const noexcept {
            return instrument == rhs.instrument && order_sys == rhs.order_sys &&
                   direction == rhs.direction && offset == rhs.offset &&
                   price == rhs.price && volume == rhs.volume;
        }
    };
    struct Entry { Key key; uint64_t hash; Payload payload; bool applied; };

    static Result compare(const Entry& e, const TradeInfo& trade) noexcept {
        if (!(e.payload == payload_of(trade))) return Result::Conflict;
        return e.applied ? Result::Duplicate : Result::Uncertain;
    }
    size_t find_slot(const Key& key, uint64_t h) const noexcept {
        const auto mask = slots_.size() - 1;
        size_t slot = static_cast<size_t>(h) & mask;
        for (;;) {
            const auto id = slots_[slot];
            if (!id) return slot;
            const auto& e = entries_[id - 1];
            if (e.hash == h && e.key == key) return slot;
            slot = (slot + 1) & mask;
        }
    }
    void reindex(size_t capacity) {
        std::vector<uint32_t> next(capacity, 0);
        const auto mask = next.size() - 1;
        for (size_t i = 0; i < used_; ++i) {
            size_t slot = static_cast<size_t>(entries_[i].hash) & mask;
            while (next[slot]) slot = (slot + 1) & mask;
            next[slot] = static_cast<uint32_t>(i + 1);
        }
        slots_.swap(next);
    }

    static bool make_key(const TradeInfo& t, Key& k) noexcept {
        const auto id = field(t.trade_id), ex = field(t.exchange_id), day = field(t.trading_day);
        const auto inst = field(t.instrument_id);
        if (id.empty() || ex.empty() || inst.empty() || inst.size() > 16 ||
            t.volume <= 0 || !std::isfinite(t.price) ||
            (t.direction != Direction::Buy && t.direction != Direction::Sell) ||
            (t.offset != Offset::Open && t.offset != Offset::Close &&
             t.offset != Offset::CloseToday && t.offset != Offset::CloseYesterday)) return false;
        // No callback-arrival date or session is substituted for a missing broker date.
        if (!t.simulated) {
            if (day.size() != 8 || day == "00000000") return false;
            for (size_t i = 0; i < 8; ++i)
                if (static_cast<unsigned>(day[i] - '0') > 9) return false;
        }
        if (day.size() >= k.day.size()) return false;
        assign(k.exchange, ex); assign(k.day, day); assign(k.id, id);
        k.simulated = t.simulated;
        return true;
    }

    static Payload payload_of(const TradeInfo& t) noexcept {
        Payload p{};
        assign(p.instrument, field(t.instrument_id));
        assign(p.order_sys, field(t.order_sys_id));
        p.direction = t.direction; p.offset = t.offset; p.price = t.price; p.volume = t.volume;
        return p;
    }
    template <size_t N>
    static void assign(std::array<char, N>& out, std::string_view s) noexcept {
        if (!s.empty()) std::memcpy(out.data(), s.data(), s.size());
    }
    template <size_t N>
    static void normalize_field(char (&out)[N]) noexcept {
        const auto s = field(out);
        if (!s.empty()) std::memmove(out, s.data(), s.size());
        std::memset(out + s.size(), 0, N - s.size());
    }

    const size_t limit_;
    size_t used_ = 0;
    std::vector<Entry> entries_;
    std::vector<uint32_t> slots_;
};

} // namespace hft
