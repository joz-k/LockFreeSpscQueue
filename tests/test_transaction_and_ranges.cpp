#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <iostream>
#include <memory>
#include <random>
#include <ranges>
#include <stdexcept>
#include <string>
#include <vector>

#include "LockFreeSpscQueue.h"

#define always_assert(condition) \
    do { \
        if (!(condition)) { \
            std::cerr << "Assertion failed at " << __FILE__ << ":" << __LINE__ \
                      << ": " #condition << std::endl; \
            std::exit(EXIT_FAILURE); \
        } \
    } while (false)

namespace {

static_assert(std::ranges::range<LockFreeSpscQueue<int>::WriteScope>);
static_assert(std::ranges::range<LockFreeSpscQueue<int>::ReadScope>);
static_assert(std::ranges::range<const LockFreeSpscQueue<int>::ReadScope>);

struct TrackedItem {
    int id = 0;
    std::string label;

    TrackedItem() = default;
    TrackedItem(int i, std::string s) : id(i), label(std::move(s)) {}

    bool operator==(const TrackedItem& other) const = default;
};

struct ThrowingItem {
    int value = 0;
    static inline int fail_after = -1;

    ThrowingItem() = default;
    explicit ThrowingItem(int v) : value(v) {
        if (fail_after == 0) {
            throw std::runtime_error("ctor");
        }
        if (fail_after > 0) {
            --fail_after;
        }
    }
    ThrowingItem(const ThrowingItem& other) : value(other.value) {
        if (fail_after == 0) {
            throw std::runtime_error("copy_ctor");
        }
        if (fail_after > 0) {
            --fail_after;
        }
    }
    ThrowingItem& operator=(const ThrowingItem& other) {
        if (fail_after == 0) {
            throw std::runtime_error("copy_assign");
        }
        if (fail_after > 0) {
            --fail_after;
        }
        value = other.value;
        return *this;
    }
    ThrowingItem(ThrowingItem&& other) noexcept : value(other.value) { other.value = -1; }
    ThrowingItem& operator=(ThrowingItem&& other) noexcept {
        value = other.value;
        other.value = -1;
        return *this;
    }
};

void test_write_transaction_paths() {
    std::vector<TrackedItem> buffer(8);
    LockFreeSpscQueue<TrackedItem> queue(buffer);

    // Advance indices to offset 6 so a 5-item reservation splits as block1=2, block2=3.
    {
        auto ws = queue.prepare_write(6);
        always_assert(ws.get_items_written() == 6);
        int idx = 0;
        for (auto& slot : ws) {
            slot = TrackedItem(idx++, "init");
        }
    }
    {
        auto rs = queue.prepare_read(6);
        always_assert(rs.get_items_read() == 6);
    }

    // 1. Mix copy try_push, move try_push, and try_emplace across block1 -> block2, plus full rejection.
    {
        auto tx = queue.try_start_write(5);
        always_assert(tx.has_value());
        always_assert(tx->capacity() == 5);
        always_assert(tx->items_pushed() == 0);

        TrackedItem copy_b1(10, "copy_b1");
        always_assert(tx->try_push(copy_b1));
        always_assert(copy_b1.label == "copy_b1"); // copied, not moved
        always_assert(tx->items_pushed() == 1);

        TrackedItem move_b1(11, "move_b1");
        always_assert(tx->try_push(std::move(move_b1)));
        always_assert(move_b1.label.empty());
        always_assert(tx->items_pushed() == 2);

        // Next 3 items land in block2 (wrapped to buffer indices 0, 1, 2).
        TrackedItem copy_b2(12, "copy_b2");
        always_assert(tx->try_push(copy_b2));
        always_assert(tx->items_pushed() == 3);

        TrackedItem move_b2(13, "move_b2");
        always_assert(tx->try_push(std::move(move_b2)));
        always_assert(move_b2.label.empty());
        always_assert(tx->items_pushed() == 4);

        always_assert(tx->try_emplace(14, "emplace_b2"));
        always_assert(tx->items_pushed() == 5);

        // All three overloads must reject once full.
        TrackedItem extra_copy(99, "extra");
        always_assert(!tx->try_push(extra_copy));
        always_assert(!tx->try_push(TrackedItem(99, "extra")));
        always_assert(!tx->try_emplace(99, "extra"));
        always_assert(tx->items_pushed() == 5);
    }

    // Verify exact order and values via const ReadScope iterator across wrap boundary.
    {
        const auto rs = queue.prepare_read(5);
        always_assert(rs.get_items_read() == 5);
        always_assert(rs.get_block1().size() == 2);
        always_assert(rs.get_block2().size() == 3);

        std::vector<TrackedItem> got;
        for (auto it = rs.begin(); it != rs.end(); ) {
            got.emplace_back(it->id, it->label);
            if (got.size() % 2 == 0) {
                auto prev = it++;
                always_assert(prev->id == got.back().id);
            } else {
                ++it;
            }
        }
        const std::vector<TrackedItem> expected = {
            {10, "copy_b1"},
            {11, "move_b1"},
            {12, "copy_b2"},
            {13, "move_b2"},
            {14, "emplace_b2"},
        };
        always_assert(got == expected);
    }

    // 2. try_emplace in block1 + partial commit + move-constructed transaction + zero-push commit.
    {
        auto tx = queue.try_start_write(4);
        always_assert(tx.has_value());
        always_assert(tx->try_emplace(20, "emp_b1"));
        auto moved_tx = std::move(*tx);
        always_assert(tx->items_pushed() == 0);
        always_assert(moved_tx.items_pushed() == 1);
        always_assert(moved_tx.capacity() == 4);
        always_assert(moved_tx.try_emplace(21, "emp_b1_2"));
    }
    always_assert(queue.get_num_items_ready() == 2);
    {
        auto tx_zero = queue.try_start_write(2);
        always_assert(tx_zero.has_value());
        always_assert(tx_zero->items_pushed() == 0);
    }
    always_assert(queue.get_num_items_ready() == 2);
    {
        auto rs = queue.prepare_read(2);
        always_assert(rs.get_items_read() == 2);
        auto it = rs.begin();
        always_assert(it->id == 20);
        ++it;
        always_assert(it->id == 21);
        ++it;
        always_assert(it == rs.end());
    }
}

void test_write_transaction_exception_safety() {
    std::vector<ThrowingItem> buffer(4);
    LockFreeSpscQueue<ThrowingItem> queue(buffer);

    // Move indices to 3 so reserving 4 splits block1=1, block2=3.
    {
        auto ws = queue.prepare_write(3);
        for (auto& s : ws) {
            s = ThrowingItem(1);
        }
    }
    {
        auto rs = queue.prepare_read(3);
        always_assert(rs.get_items_read() == 3);
    }

    // Throw on first copy in block1: 0 items committed.
    {
        ThrowingItem a(10);
        bool caught = false;
        try {
            auto tx = queue.try_start_write(4);
            always_assert(tx.has_value());
            ThrowingItem::fail_after = 0;
            (void)tx->try_push(a);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        ThrowingItem::fail_after = -1;
        always_assert(caught);
        always_assert(queue.get_num_items_ready() == 0);
    }

    // Succeed on block1[0] and block2[0], throw on block2[1]: exactly 2 items committed.
    {
        ThrowingItem a(100), b(200), c(300);
        bool caught = false;
        try {
            auto tx = queue.try_start_write(4);
            always_assert(tx.has_value());
            ThrowingItem::fail_after = 2;
            always_assert(tx->try_push(a));
            always_assert(tx->try_push(b));
            (void)tx->try_push(c);
        } catch (const std::runtime_error&) {
            caught = true;
        }
        ThrowingItem::fail_after = -1;
        always_assert(caught);
        always_assert(queue.get_num_items_ready() == 2);
        auto rs = queue.prepare_read(4);
        always_assert(rs.get_items_read() == 2);
        std::vector<int> vals;
        for (const auto& item : rs) {
            vals.push_back(item.value);
        }
        always_assert((vals == std::vector<int>{100, 200}));
    }
}

void test_scope_iterators_boundaries() {
    std::vector<int> buffer(8);
    LockFreeSpscQueue<int> queue(buffer);

    // 1. Empty scopes and moved-from scopes: begin() == end().
    {
        auto ws0 = queue.prepare_write(0);
        always_assert(ws0.get_items_written() == 0);
        always_assert(ws0.begin() == ws0.end());

        auto rs0 = queue.prepare_read(4);
        always_assert(rs0.get_items_read() == 0);
        always_assert(rs0.begin() == rs0.end());
        const auto& crs0 = rs0;
        always_assert(crs0.begin() == crs0.end());

        auto ws_src = queue.prepare_write(3);
        auto ws_dst = std::move(ws_src);
        always_assert(ws_src.begin() == ws_src.end());
        int v = 1;
        for (int& slot : ws_dst) {
            slot = v++;
        }
    }

    // 2. Non-wrapping read hitting exact end of buffer (start_index=3, block1=5, block2=0).
    {
        auto rs = queue.prepare_read(3);
        always_assert(rs.get_items_read() == 3);
        std::vector<int> got(rs.begin(), rs.end());
        always_assert((got == std::vector<int>{1, 2, 3}));
    }
    {
        const std::vector<int> src = {10, 20, 30, 40, 50};
        auto ws = queue.prepare_write(5);
        always_assert(ws.get_block1().size() == 5);
        always_assert(ws.get_block2().empty());
        auto [in_end, out_end] = std::ranges::copy(src, ws.begin());
        always_assert(in_end == src.end());
        always_assert(out_end == ws.end());
    }
    {
        auto rs = queue.prepare_read(5);
        always_assert(rs.get_block1().size() == 5);
        always_assert(rs.get_block2().empty());
        // Verify mutable->const iterator conversion and equality.
        LockFreeSpscQueue<int>::ReadScope::const_iterator cit = rs.begin();
        const auto& crs = rs;
        always_assert(cit == crs.begin());
        std::vector<int> got;
        for (; cit != crs.end(); ++cit) {
            got.push_back(*cit);
        }
        always_assert((got == std::vector<int>{10, 20, 30, 40, 50}));
    }

    // 3. Wrapping write and read (start_index=5, block1=3, block2=3 -> total 6 < capacity 8).
    {
        // Advance from 0 to 5 first.
        {
            auto ws = queue.prepare_write(5);
            for (int& x : ws) x = 0;
        }
        {
            auto rs = queue.prepare_read(5);
            always_assert(rs.get_items_read() == 5);
        }
        const std::vector<int> src = {101, 102, 103, 104, 105, 106};
        {
            auto ws = queue.prepare_write(6);
            always_assert(ws.get_block1().size() == 3);
            always_assert(ws.get_block2().size() == 3);
            auto [in_end, out_end] = std::ranges::copy(src, ws.begin());
            always_assert(in_end == src.end());
            always_assert(out_end == ws.end());
        }
        {
            auto rs = queue.prepare_read(6);
            always_assert(rs.get_block1().size() == 3);
            always_assert(rs.get_block2().size() == 3);
            std::vector<int> got;
            for (int x : rs) {
                got.push_back(x);
            }
            always_assert(got == src);
        }
    }

    // 4. Moved-from ReadScope: begin() == end() (both mutable and const).
    {
        {
            auto ws = queue.prepare_write(2);
            for (int& x : ws) x = 7;
        }
        auto rs1 = queue.prepare_read(2);
        auto rs2 = std::move(rs1);
        always_assert(rs1.begin() == rs1.end());
        const auto& crs1 = rs1;
        always_assert(crs1.begin() == crs1.end());
        always_assert(rs2.get_items_read() == 2);
    }
}

void test_differential_against_deque() {
    for (size_t cap : {size_t{1}, size_t{2}, size_t{4}, size_t{8}, size_t{16}, size_t{64}}) {
        std::vector<int64_t> buf(cap);
        LockFreeSpscQueue<int64_t> q(buf);
        std::deque<int64_t> ref;
        std::mt19937_64 rng(20270102ULL + cap);

        for (size_t step = 0; step < 3000; ++step) {
            const int op = static_cast<int>(rng() % 4);
            const size_t req = static_cast<size_t>(rng() % (cap + 2));

            if (op == 0) {
                auto tx = q.try_start_write(req);
                const size_t expect_cap = std::min(req, cap - ref.size());
                if (expect_cap == 0) {
                    always_assert(!tx.has_value());
                } else {
                    always_assert(tx.has_value());
                    always_assert(tx->capacity() == expect_cap);
                    const size_t to_push = static_cast<size_t>(rng() % (expect_cap + 2));
                    for (size_t k = 0; k < to_push; ++k) {
                        const int64_t v = static_cast<int64_t>(rng());
                        const bool ok = (k & 1) ? tx->try_emplace(v) : tx->try_push(v);
                        if (k < expect_cap) {
                            always_assert(ok);
                            ref.push_back(v);
                        } else {
                            always_assert(!ok);
                        }
                        always_assert(tx->items_pushed() == std::min(k + 1, expect_cap));
                    }
                }
            } else if (op == 1) {
                const size_t safe_req = (cap >= 2) ? std::min(req, cap - 1) : req;
                auto ws = q.prepare_write(safe_req);
                const size_t expect_n = std::min(safe_req, cap - ref.size());
                always_assert(ws.get_items_written() == expect_n);
                size_t count = 0;
                for (int64_t& slot : ws) {
                    const int64_t v = static_cast<int64_t>(rng());
                    slot = v;
                    ref.push_back(v);
                    ++count;
                }
                always_assert(count == expect_n);
            } else if (op == 2) {
                const size_t safe_req = (cap >= 2) ? std::min(req, cap - 1) : req;
                auto rs = q.prepare_read(safe_req);
                const size_t expect_n = std::min(safe_req, ref.size());
                always_assert(rs.get_items_read() == expect_n);
                size_t count = 0;
                for (const int64_t& item : rs) {
                    always_assert(item == ref.front());
                    ref.pop_front();
                    ++count;
                }
                always_assert(count == expect_n);
            } else {
                const size_t expect_n = std::min(req, ref.size());
                const size_t got = q.try_read(req, [&](auto b1, auto b2) {
                    for (int64_t v : b1) {
                        always_assert(v == ref.front());
                        ref.pop_front();
                    }
                    for (int64_t v : b2) {
                        always_assert(v == ref.front());
                        ref.pop_front();
                    }
                });
                always_assert(got == expect_n);
            }
            always_assert(q.get_num_items_ready() == ref.size());
            always_assert(q.get_num_free() == cap - ref.size());
        }
    }
}

} // namespace

int main() {
    test_write_transaction_paths();
    test_write_transaction_exception_safety();
    test_scope_iterators_boundaries();
    test_differential_against_deque();
    std::cout << "Transaction and range iterator tests PASSED.\n";
    return EXIT_SUCCESS;
}
