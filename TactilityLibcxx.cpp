// libstdc++ functions a Tactility device app needs and Tactility does not
// export to apps (see TactilityLibc.c for why they are defined in the app).
//
// These are the out-of-line parts of std::unordered_map/set, std::list,
// std::make_shared, erasing from a std::map/set, and std::format that live in
// libstdc++.so rather than in its headers. Every
// caller is inside the app, so they only have to agree with each other, not
// with the firmware's copies: the hash need not be libstdc++'s, and the bucket
// counts need only be primes the policy then keeps to.

#if defined(DEKI_TACTILITY_TARGET) && defined(ESP_PLATFORM) && !defined(DEKI_EDITOR)

#include <pthread.h>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <list>
#include <locale>
#include <memory>
#include <string>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <utility>

#include "TactilityFloatText.h"
#include "TactilityTreeErase.h"

namespace
{

bool IsPrime(std::size_t n)
{
    if (n < 2)
    {
        return false;
    }
    if (n % 2 == 0)
    {
        return n == 2;
    }
    for (std::size_t d = 3; d <= n / d; d += 2)
    {
        if (n % d == 0)
        {
            return false;
        }
    }
    return true;
}

std::size_t NextPrime(std::size_t n)
{
    if (n <= 2)
    {
        return 2;
    }
    if (n % 2 == 0)
    {
        ++n;
    }
    while (!IsPrime(n))
    {
        if (n > SIZE_MAX - 2)
        {
            return SIZE_MAX;
        }
        n += 2;
    }
    return n;
}

}  // namespace

namespace std
{

// MurmurHash2 (Austin Appleby, public domain), the 32-bit hash libstdc++
// itself uses where size_t is 32 bits.
size_t _Hash_bytes(const void* ptr, size_t len, size_t seed)
{
    const uint32_t m = 0x5bd1e995;
    const int r = 24;
    uint32_t h = static_cast<uint32_t>(seed) ^ static_cast<uint32_t>(len);
    const auto* data = static_cast<const unsigned char*>(ptr);

    while (len >= 4)
    {
        uint32_t k;
        std::memcpy(&k, data, sizeof(k));
        k *= m;
        k ^= k >> r;
        k *= m;
        h *= m;
        h ^= k;
        data += 4;
        len -= 4;
    }
    switch (len)
    {
        case 3: h ^= static_cast<uint32_t>(data[2]) << 16; [[fallthrough]];
        case 2: h ^= static_cast<uint32_t>(data[1]) << 8; [[fallthrough]];
        case 1: h ^= data[0]; h *= m;
    }
    h ^= h >> 13;
    h *= m;
    h ^= h >> 15;
    return h;
}

namespace __detail
{

// The smallest prime bucket count of at least n, and the element count at
// which the table must grow next.
size_t _Prime_rehash_policy::_M_next_bkt(size_t n) const
{
    const size_t buckets = n == 0 ? 1 : NextPrime(n);
    const float resize = static_cast<float>(buckets) * _M_max_load_factor;
    _M_next_resize = resize >= static_cast<float>(SIZE_MAX) ? SIZE_MAX : static_cast<size_t>(resize);
    return buckets;
}

// Whether inserting n_ins elements into a table of n_bkt buckets holding
// n_elt must grow it, and to how many buckets. An empty table starts with
// room for 11 elements.
pair<bool, size_t> _Prime_rehash_policy::_M_need_rehash(size_t n_bkt, size_t n_elt, size_t n_ins) const
{
    if (n_elt + n_ins <= _M_next_resize)
    {
        return { false, 0 };
    }
    size_t wanted = n_elt + n_ins;
    if (_M_next_resize == 0 && wanted < 11)
    {
        wanted = 11;
    }
    const float min_bkts = static_cast<float>(wanted) / _M_max_load_factor;
    if (min_bkts >= static_cast<float>(n_bkt))
    {
        const size_t grown = n_bkt * _S_growth_factor;
        const size_t needed = static_cast<size_t>(min_bkts) + 1;
        return { true, _M_next_bkt(needed > grown ? needed : grown) };
    }
    _M_next_resize = static_cast<size_t>(static_cast<float>(n_bkt) * _M_max_load_factor);
    return { false, 0 };
}

// A std::list node's links. A list is a ring through its sentinel node.

// Puts this node in front of `position`.
void _List_node_base::_M_hook(_List_node_base* const position) noexcept
{
    _M_next = position;
    _M_prev = position->_M_prev;
    position->_M_prev->_M_next = this;
    position->_M_prev = this;
}

// Takes this node out of its list; its own links are left as they were.
void _List_node_base::_M_unhook() noexcept
{
    _M_prev->_M_next = _M_next;
    _M_next->_M_prev = _M_prev;
}

// Moves the nodes [first, last) in front of this one (splice). They may come
// from this list or another; nothing moves when this node is `last`.
void _List_node_base::_M_transfer(_List_node_base* const first, _List_node_base* const last) noexcept
{
    if (this == last)
    {
        return;
    }
    _List_node_base* const lastNode = last->_M_prev;
    _List_node_base* const before = first->_M_prev;

    // Close the gap they leave.
    before->_M_next = last;
    last->_M_prev = before;

    // And link them in between this node and the one before it.
    _List_node_base* const previous = _M_prev;
    previous->_M_next = first;
    first->_M_prev = previous;
    lastNode->_M_next = this;
    _M_prev = lastNode;
}

}  // namespace __detail

// Without RTTI, make_shared marks its control block with the address of a
// private tag object (_S_ti) instead of a real type_info.
bool _Sp_make_shared_tag::_S_eq(const type_info& ti) noexcept
{
    return &ti == &_S_ti();
}

// std::thread over the pthreads Tactility does export. ESP-IDF's libstdc++
// is built on gthr-posix, so a thread's native handle is a pthread_t, as here.

namespace
{

// Big enough for a game's worker (ESP-IDF's pthread default is 3 KB).
constexpr size_t kThreadStackBytes = 8192;

}  // namespace

thread::_State::~_State() = default;

void thread::_M_start_thread(unique_ptr<_State> state, void (*)())
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kThreadStackBytes);
    // ESP-IDF's pthread_attr_t owns nothing, so it needs no destroy (which
    // Tactility does not export).
    // A lambda here, not a free function: thread::_State is private.
    void* (*run)(void*) = [](void* p) -> void*
    {
        unique_ptr<_State> owned(static_cast<_State*>(p));
        owned->_M_run();
        return nullptr;
    };
    if (pthread_create(&_M_id._M_thread, &attr, run, state.get()) != 0)
    {
        abort();  // libstdc++ throws system_error; there are no exceptions here
    }
    state.release();
}

void thread::join()
{
    if (!joinable() || pthread_join(_M_id._M_thread, nullptr) != 0)
    {
        abort();
    }
    _M_id = id();
}

void thread::detach()
{
    if (!joinable() || pthread_detach(_M_id._M_thread) != 0)
    {
        abort();
    }
    _M_id = id();
}

void this_thread::__sleep_for(chrono::seconds s, chrono::nanoseconds ns)
{
    // usleep in slices: ESP-IDF's takes any length, but a useconds_t of a
    // long sleep would overflow.
    uint64_t us = static_cast<uint64_t>(s.count()) * 1000000u + static_cast<uint64_t>(ns.count() + 999) / 1000u;
    while (us > 0)
    {
        const uint64_t slice = us > 1000000u ? 1000000u : us;
        usleep(static_cast<useconds_t>(slice));
        us -= slice;
    }
}

// std::condition_variable over the pthread_cond calls Tactility does
// export. It exports no pthread_cond_wait, so a wait is a timed wait whose
// time never comes: a condition variable may wake early, and every caller
// waits in a loop on its condition, so an early wake would be harmless too.
condition_variable::condition_variable() noexcept = default;

condition_variable::~condition_variable() noexcept = default;

void condition_variable::notify_one() noexcept
{
    _M_cond.notify_one();
}

void condition_variable::notify_all() noexcept
{
    _M_cond.notify_all();
}

void condition_variable::wait(unique_lock<mutex>& lock)
{
    __gthread_time_t never{};
    never.tv_sec = static_cast<time_t>(1) << 40;  // some 35,000 years after 1970
    _M_cond.wait_until(*lock.mutex(), never);
}

// What a joinable std::thread's destructor calls.
void terminate() noexcept
{
    abort();
}

// Erasing from a std::map or std::set. Tactility exports the tree's insert
// but not this; see TactilityTreeErase.h.
_Rb_tree_node_base* _Rb_tree_rebalance_for_erase(_Rb_tree_node_base* const z, _Rb_tree_node_base& header) throw()
{
    return DekiTactility::RebalanceForErase(z, header);
}

// std::format. It writes floats with these; see TactilityFloatText.h.
to_chars_result to_chars(char* first, char* last, float value) noexcept
{
    return DekiTactility::FloatToChars(first, last, value);
}

to_chars_result to_chars(char* first, char* last, float value, chars_format format) noexcept
{
    return DekiTactility::FloatToChars(first, last, value, format);
}

to_chars_result to_chars(char* first, char* last, float value, chars_format format, int precision) noexcept
{
    return DekiTactility::FloatToChars(first, last, value, format, precision);
}

to_chars_result to_chars(char* first, char* last, double value) noexcept
{
    return DekiTactility::FloatToChars(first, last, value);
}

to_chars_result to_chars(char* first, char* last, double value, chars_format format) noexcept
{
    return DekiTactility::FloatToChars(first, last, value, format);
}

to_chars_result to_chars(char* first, char* last, double value, chars_format format, int precision) noexcept
{
    return DekiTactility::FloatToChars(first, last, value, format, precision);
}

// And it asks a std::locale how to write a number with the 'L' option. There
// is one locale here, the classic one ("C"), with no facets: std::format sees
// that it is the classic one and writes the number plainly.
locale::locale() noexcept : _M_impl(nullptr)
{
}

locale::locale(const locale& other) noexcept : _M_impl(other._M_impl)
{
}

locale::~locale() noexcept = default;

const locale& locale::classic()
{
    // Zeroed memory, as a locale of its own would need a guard and a
    // destructor at exit.
    alignas(locale) static constinit unsigned char s_Classic[sizeof(locale)] = {};
    return *reinterpret_cast<const locale*>(s_Classic);
}

bool locale::operator==(const locale&) const noexcept
{
    return true;
}

string locale::name() const
{
    return "C";
}

// What looking up a facet starts with. Only a bool with 'L' gets here
// ("{:L}"), for the locale's word for true, which there is none of.
size_t locale::id::_M_id() const noexcept
{
    abort();
}

template locale::id numpunct<char>::id;

void __throw_bad_cast()
{
    abort();
}

}  // namespace std

#endif
