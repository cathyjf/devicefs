// SPDX-FileCopyrightText: Copyright 2026 Cathy J. Fitzpatrick <cathy@cathyjf.com>
// SPDX-License-Identifier: GPL-3.0-or-later

export module devicefs.bitmap_set;

import std;
import <devicefs/windows_imports.h>;
import devicefs.terminal.safecast;
import devicefs.supervisor.math;

#ifdef _M_X64
import <isa_availability.h>;
#endif

namespace realloc_vector_detail {

template <class T>
constexpr auto max_size =
    std::numeric_limits<std::size_t>::max() / sizeof(T);

template <class T>
constexpr auto is_size_constant = false;

template <std::size_t Value>
constexpr auto is_size_constant<
    std::integral_constant<std::size_t, Value>> = true;

// This implementation of `max` is similar to `std::max` except that, unlike
// the MSVC implementation of `std::max`, it avoids an out-of-line call when
// there are more than two operands.
[[msvc::forceinline, nodiscard]]
constexpr auto max(const auto &first, const auto &second,
    const auto &...remaining) noexcept
    -> decltype(std::max({first, second, remaining...})) {
    if constexpr (sizeof...(remaining) == 0) {
        return (first > second) ? first : second;
    } else if (first > second) {
        return max(first, remaining...);
    } else {
        return max(second, remaining...);
    }
}

} // namespace realloc_vector_detail

namespace devicefs {

template <class T>
concept StorageExposingRange = requires {
    std::data(std::declval<T>());
    std::size(std::declval<T>());
};

// Constraint on `T` if `ZeroInitialize` is `true`:
//   An all-zero object representation must be a valid `T`.
export template <class T, bool ZeroInitialize = true,
    class MaxSizeType = std::integral_constant<
        std::size_t, realloc_vector_detail::max_size<T>>>
    requires (std::is_implicit_lifetime_v<T> &&
        std::is_trivially_copyable_v<T> &&
        (alignof(T) <= MEMORY_ALLOCATION_ALIGNMENT) &&
        (realloc_vector_detail::is_size_constant<MaxSizeType> ||
            (std::is_same_v<MaxSizeType, std::size_t>)))
class ReallocVector {
public:
    constexpr static auto max_size = realloc_vector_detail::max_size<T>;

    explicit constexpr ReallocVector() noexcept
        requires (realloc_vector_detail::is_size_constant<MaxSizeType>) :
        max_size_{} {
        static_assert(MaxSizeType::value <= max_size);
    }

    // A user-specified `maximum_size` is a memory-management hint and not a
    // constraint on the observable behavior of the `ReallocVector`.
    explicit constexpr ReallocVector(const std::size_t maximum_size = max_size)
        noexcept
        requires (!realloc_vector_detail::is_size_constant<MaxSizeType>) :
        max_size_{std::min(maximum_size, max_size)} {}

    // Preconditions:
    //   (1) The construction of a new `T` from the provided arguments must not
    //       access any memory within the existing elements of this container.
    //
    //   (2) `size_ < max_size_` is true.
    [[gsl::suppress("26445", justification:
        "This code creates objects generically. No benefit would be "
        "gained by adding special treatment for `std::string_view`.")]]
    [[msvc::forceinline]]
    auto emplace_back(auto &&...arguments) -> auto & {
        if constexpr (sizeof(T) == 1) {
            // This check needs to protect only against integer overflow.
            // It does not need to duplicate the logic of `resize`.
            if (size_ == max_size) [[unlikely]] {
                throw std::bad_alloc{};
            }
        }
        const auto index = size_;
        resize(size_ + 1);
        auto restore_previous_size = make_size_rollback_guard<
            noexcept(T{std::forward<decltype(arguments)>(arguments)...})>();
        auto &object = *::new (storage_.get() + index) T{
            std::forward<decltype(arguments)>(arguments)...};
        restore_previous_size.release();
        return object;
    }

    // Precondition:
    //   The input range must not intersect this container's storage.
    auto append(const auto &range)
        requires (StorageExposingRange<decltype(range)> &&
            (sizeof(*std::data(range)) == sizeof(T))) {
        const auto growth = std::size(range);
        if (growth == 0) {
            return;
        } else if (growth > (max_size_ - size_)) [[unlikely]] {
            throw std::bad_alloc{};
        }
        const auto index = size_;
        resize(size_ + growth);
        std::memcpy(storage_.get() + index, std::data(range),
            sizeof(T) * growth);
    }

    // Precondition: `new_size <= max_size_` is true.
    [[msvc::forceinline]]
    auto resize(const std::size_t new_size) -> void {
        if ((new_size >= size_) && (new_size <= reservation_)) [[likely]] {
            size_ = new_size;
        } else {
            resize_allocation(new_size);
        }
    }

    constexpr auto clear() noexcept -> void {
        size_ = reservation_ = 0;
        storage_.reset();
    }

    [[msvc::forceinline]]
    auto operator[](this auto &&self, const std::size_t index) noexcept
        -> decltype(auto) {
        return std::forward_like<decltype(self)>(self.storage_[index]);
    }

    template <class Element, class Self>
        requires (std::same_as<Element, const T> ||
            (std::same_as<Element, T> &&
                !std::is_const_v<std::remove_reference_t<Self>>))
    [[msvc::forceinline]]
    operator std::span<Element>(this Self &&self) noexcept {
        return {self.data(), self.size()};
    }

    [[msvc::forceinline]]
    auto data(this auto &&self) noexcept
        -> std::conditional_t<
            std::is_const_v<std::remove_reference_t<decltype(self)>>,
            const T *, T *> {
        return self.storage_.get();
    }

    [[msvc::forceinline]]
    auto size() const noexcept -> std::size_t {
        return size_;
    }

private:
    template <bool NoThrowConstruction>
    [[msvc::forceinline]]
    auto make_size_rollback_guard() noexcept {
        if constexpr (NoThrowConstruction) {
            struct EmptyGuard {
                [[msvc::forceinline]]
                constexpr auto release() const noexcept {}
            };
            return EmptyGuard{};
        } else {
            return wil::scope_exit([this] [[msvc::forceinline]] noexcept {
                --size_;
                if constexpr (ZeroInitialize) {
                    std::memset(storage_.get() + size_, 0, sizeof(T));
                }
                // Re-enable implicit object creation in the slot where
                // construction failed.
                std::ignore = ::operator new(sizeof(T), storage_.get() + size_);
            });
        }
    }

    // Precondition: `new_size <= max_size_` is true.
    [[msvc::noinline]]
    auto resize_allocation(const std::size_t new_size) -> void {
        // MSVC has been observed at times to prioritize the body of the first
        // `if` statement within a function, regardless of whether it is
        // annotated with an `[[unlikely]]` modifier. This is why the more
        // common `new_size != 0` case appears first even though its source
        // is much longer than the alternative case.
        if (new_size != 0) [[likely]] {
            if (new_size > max_size_) [[unlikely]] {
                throw std::bad_alloc{};
            }
            const auto [new_reservation, new_reservation_bytes] =
                new_reservation_size(new_size);
            [[gsl::suppress("26408", justification:
                "`realloc` is required to resize a memory allocation.")]]
            auto *const buffer = static_cast<T *>(std::realloc(
                storage_.get(), new_reservation_bytes));
            if (!buffer) {
                throw std::bad_alloc{};
            }
            storage_.release();
            storage_.reset(buffer);
            if constexpr (ZeroInitialize) {
                if (new_reservation > reservation_) {
                    std::memset(buffer + reservation_, 0,
                        (new_reservation - reservation_) * sizeof(T));
                }
            }
            reservation_ = new_reservation;
            size_ = new_size;
        } else {
            [[msvc::forceinline_calls]]
            clear();
        }
    }

    [[msvc::forceinline, nodiscard]]
    auto new_reservation_size(const std::size_t new_size) const noexcept {
        struct Reservation {
            std::size_t items;
            std::size_t bytes;
        };
        if (new_size < size_) {
            return Reservation{new_size, new_size * sizeof(T)};
        }
        const auto tentative_items = [this, new_size] [[msvc::forceinline]] {
            const auto minimum_reservation = std::min<std::size_t>(
                10uz, max_size_);
            constexpr auto geometric_factor = 2uz;
            const auto fraction_max_size = max_size_ / geometric_factor;
            const auto proposed_max = (reservation_ > fraction_max_size) ?
                max_size_ : (reservation_ * geometric_factor);
            return realloc_vector_detail::max(new_size, minimum_reservation,
                proposed_max);
        }();
        // On Windows, `std::realloc` always allocates a memory block aligned to
        // `MEMORY_ALLOCATION_ALIGNMENT`, so rounding the requested bytes up to
        // that alignment exposes additional space without a larger allocation.
        const auto tentative_bytes = tentative_items * sizeof(T);
        const auto rounded_bytes = devicefs::math::RoundUp<
            MEMORY_ALLOCATION_ALIGNMENT>(tentative_bytes);
        if ((rounded_bytes == 0) || (rounded_bytes == tentative_bytes)) {
            return Reservation{tentative_items, tentative_bytes};
        } else {
            return Reservation{rounded_bytes / sizeof(T), rounded_bytes};
        }
    }

    [[msvc::no_unique_address]] MaxSizeType max_size_;
    std::size_t size_{};
    std::size_t reservation_{};
    std::unique_ptr<T[], decltype([](auto *const buffer) static noexcept {
        [[gsl::suppress("26408", justification:
            "`free` releases memory allocated with `realloc` above.")]]
        std::free(buffer);
    })> storage_{};
};

export
using ReallocUtf8String = devicefs::ReallocVector<char8_t, false>;

export template <class PrefixIterator,
    class PrefixEndIterator = PrefixIterator,
    class TailIterator = PrefixIterator>
class DisjointIterator {
    constexpr static auto kHasSimpleTail =
        std::is_pointer_v<std::remove_reference_t<PrefixIterator>> &&
        std::is_pointer_v<std::remove_reference_t<PrefixEndIterator>> &&
        std::is_pointer_v<std::remove_reference_t<TailIterator>> &&
        std::is_convertible_v<
            std::remove_pointer_t<std::remove_reference_t<
                TailIterator>>(*)[],
            std::remove_pointer_t<std::remove_reference_t<
                PrefixIterator>>(*)[]>;
    using dereference_type = std::common_reference_t<
        std::iter_reference_t<PrefixIterator>,
        std::iter_reference_t<TailIterator>>;
public:
    using difference_type = std::ptrdiff_t;
    using value_type = std::remove_cvref_t<dereference_type>;

    [[msvc::forceinline]]
    DisjointIterator(const PrefixIterator cursor) noexcept :
        cursor_{cursor} {}

    // Precondition: `first` is a nonempty span.
    template <class Range>
        requires StorageExposingRange<const Range &>
    [[msvc::forceinline]]
    DisjointIterator(const Range &first, const TailIterator tail) noexcept :
        cursor_{std::data(first)},
        crossover_{std::data(first) + std::size(first)},
        tail_{tail} {}

    // Precondition: `first` is a nonempty range.
    template <class Range>
        requires (!StorageExposingRange<const Range &>)
    [[msvc::forceinline]]
    DisjointIterator(const Range &first, const TailIterator tail) noexcept :
        cursor_{first.begin()},
        crossover_{first.end()},
        tail_{tail} {}

    [[gsl::suppress("26445", justification:
        "This code dereferences a pointer generically. No benefit would be "
        "gained by adding special treatment for `std::string_view`.")]]
    [[msvc::forceinline]]
    auto operator*(this auto &&self) noexcept -> dereference_type {
        if constexpr (kHasSimpleTail) {
            return *self.cursor_;
        } else if (self.cursor_ != self.crossover_) {
            return *self.cursor_;
        } else {
            return *self.tail_;
        }
    }
    [[msvc::forceinline]]
    auto operator->(this auto &&self) noexcept {
        return std::addressof(*self);
    }
    [[msvc::forceinline]]
    auto operator++() noexcept -> decltype(auto) {
        if constexpr (kHasSimpleTail) {
            if (++cursor_ == crossover_) {
                cursor_ = tail_;
                crossover_ = nullptr;
            }
        } else if (cursor_ != crossover_) {
            ++cursor_;
        } else {
            ++tail_;
        }
        return *this;
    }
    [[msvc::forceinline]]
    auto operator++(this auto &self, int) noexcept {
        auto previous = self;
        ++self;
        return previous;
    }
    // Precondition: `other` is the end sentinel for this range.
    [[msvc::forceinline]]
    auto operator!=(const auto other) const noexcept {
        if constexpr (kHasSimpleTail) {
            return (cursor_ != other) || crossover_;
        } else {
            return (cursor_ != crossover_) || (tail_ != other);
        }
    }
    // Precondition: `other` is the end sentinel for this range.
    [[msvc::forceinline]]
    auto operator==(this auto &&self, auto &&other) noexcept {
        return !self.operator!=(std::forward<decltype(other)>(other));
    }
private:
    PrefixIterator cursor_{};
    PrefixEndIterator crossover_{};
    TailIterator tail_{};
};

template <class Range, class TailIterator>
    requires StorageExposingRange<const Range &>
DisjointIterator(const Range &, TailIterator) -> DisjointIterator<
    decltype(std::data(std::declval<const Range &>())),
    decltype(std::data(std::declval<const Range &>())),
    TailIterator>;

template <class Range, class TailIterator>
    requires (!StorageExposingRange<const Range &>)
DisjointIterator(const Range &, TailIterator) -> DisjointIterator<
    decltype(std::declval<const Range &>().begin()),
    decltype(std::declval<const Range &>().end()),
    TailIterator>;

export template <class Prefix, class Tail>
class DisjointRange {
    constexpr static auto kTailExposesStorage =
        StorageExposingRange<const Tail &>;
public:
    const Prefix &prefix;
    const Tail &tail;

    // Precondition: `prefix` is nonempty.
    auto begin() const noexcept {
        if constexpr (kTailExposesStorage) {
            return devicefs::DisjointIterator{prefix, std::data(tail)};
        } else {
            return devicefs::DisjointIterator{prefix, tail.begin()};
        }
    }
    auto end() const noexcept {
        if constexpr (kTailExposesStorage) {
            return std::data(tail) + std::size(tail);
        } else {
            return tail.end();
        }
    }
    auto size() const requires requires {
        devicefs::math::SafeSum<std::size_t>(
            std::size(prefix), std::size(tail));
    } {
        return devicefs::math::SafeSum<std::size_t>(
            std::size(prefix), std::size(tail));
    }
};

// Effect:
//   The returned `DisjointRange` borrows both operands and does not extend
//   their lifetimes.
//
// Note:
//   Defining this `operator+` as a member function of `DisjointRange` was
//   observed to lead to MSVC crashing.
export template <class Prefix, class Tail>
constexpr auto operator+(const DisjointRange<Prefix, Tail> &left,
    const auto &right) noexcept {
    return devicefs::DisjointRange{left, right};
}

export template <class T, std::size_t InlineCapacity = 0>
    requires ((requires { typename ReallocVector<T, false>; }) && (
        (InlineCapacity == 0) ||
        (InlineCapacity < ReallocVector<T, false>::max_size)))
__pragma(warning(push))
__pragma(warning(disable : 26495, justification:
    "The inline buffer is intentionally uninitialized. Callers are responsible "
    "for accessing only initialized elements."))
__pragma(warning(disable : 26490, justification:
    "`reinterpret_cast` is used to provide typed pointers to objects created in "
    "raw storage without needing to retain typed pointers as class members."))
class DisjointReallocVector {
public:
    // This user-defined constructor prevents the inline buffer from being
    // zero-initialized by value construction of this type.
    [[msvc::forceinline]]
    DisjointReallocVector() noexcept requires (InlineCapacity != 0) {}

    // Precondition:
    //   `span` is nonempty.
    //
    // Requirement:
    //   The buffer described by `span` must outlive every instance of
    //   `DisjointReallocVector` that contains a view into that buffer.
    [[msvc::forceinline]]
    DisjointReallocVector(const std::span<T> span) noexcept
        requires (InlineCapacity == 0) :
            inline_{std::as_writable_bytes(span)} {}

    // Precondition:
    //   The preconditions for `ReallocVector::emplace_back` must be satisfied.
    [[gsl::suppress("26445", justification:
        "This code creates objects generically. No benefit would be "
        "gained by adding special treatment for `std::string_view`.")]]
    [[msvc::forceinline]]
    auto emplace_back(auto &&...arguments) -> decltype(auto) {
        if (inline_bytes_ < inline_.size()) {
            auto &object = *::new (inline_.data() + inline_bytes_) T{
                std::forward<decltype(arguments)>(arguments)...};
            inline_bytes_ += sizeof(T);
            return (object);
        }
        return heap_.emplace_back(
            std::forward<decltype(arguments)>(arguments)...);
    }

    [[msvc::forceinline]]
    auto front() const noexcept -> decltype(auto) {
        return *std::launder(reinterpret_cast<const T*>(inline_.data()));
    }

    [[msvc::forceinline]]
    auto begin() const noexcept -> DisjointIterator<const T *> {
        const auto *const first =
            std::launder(reinterpret_cast<const T *>(inline_.data()));
        if (inline_bytes_ < inline_.size()) {
            return {first};
        }
        constexpr auto extent = (InlineCapacity != 0) ?
            InlineCapacity : std::dynamic_extent;
        return {
            std::span<const T, extent>{first,
                reinterpret_cast<const T *>(inline_.data() + inline_.size())},
            heap_.data()};
    }

    [[msvc::forceinline]]
    auto end() const noexcept -> const T * {
        if (inline_bytes_ < inline_.size()) {
            return reinterpret_cast<const T *>(inline_.data() + inline_bytes_);
        }
        return heap_.data() + heap_.size();
    }

    [[msvc::forceinline]]
    auto size() const noexcept {
        return (inline_bytes_ / sizeof(T)) + heap_.size();
    }
private:
    alignas((InlineCapacity == 0) ? 0 : alignof(T))
        std::conditional_t<InlineCapacity == 0, std::span<std::byte>,
            std::array<std::byte, sizeof(T) * InlineCapacity>> inline_;
    std::size_t inline_bytes_{};
    ReallocVector<T, false> heap_;
};
__pragma(warning(pop))

} // namespace devicefs

namespace devicefs::bitmap_set_detail {

template <std::uint64_t BlockSize>
[[msvc::forceinline]]
constexpr auto fast_fail_if_misaligned(const auto value) noexcept -> void {
    if ((value % BlockSize) != 0) [[unlikely]] {
        __fastfail(FAST_FAIL_INVALID_ARG);
    }
}

template <bool use_intrinsic>
struct popcnt_invoker {
    [[msvc::forceinline]]
    constexpr static auto operator()(const std::uint64_t value) noexcept {
        if constexpr (use_intrinsic) {
            return __popcnt64(value);
        } else {
            return std::popcount(value);
        }
    }
};

// Examination of the generated code in the MSVC 14.51 x64 binary showed
// that `std::popcount` tested CPU support for `POPCNT` on every word
// iteration in the bitmap insertion and merge loops.
//
// For arm64 machines and those x64 machines that support the `__popcnt64`
// intrinsic, the technique used here allows CPU support to be tested only
// once per outer set operation, rather than once per inner loop iteration.
[[msvc::forceinline]]
constexpr auto invoke_with_popcnt(auto &&function)
    -> decltype(auto) {
    const auto use_popcnt_intrinsic = [] [[msvc::forceinline]]
        constexpr static noexcept {
        if consteval {
            return false;
        }
#ifdef _M_ARM64
        return true;
#elifdef _M_X64
        return __check_isa_support(__IA_SUPPORT_SSE42, 0);
#else
        return false;
#endif
    };
    if (use_popcnt_intrinsic()) {
        [[msvc::forceinline_calls]]
        return std::forward<decltype(function)>(function).
            template operator()<popcnt_invoker<true>>();
    }
    [[msvc::noinline_calls]]
    return std::forward<decltype(function)>(function).
        template operator()<popcnt_invoker<false>>();
}

} // namespace devicefs::bitmap_set_detail

export namespace devicefs {

template <std::uint64_t BlockSize>
class MaybeBitmapSet;

// Store a set of byte offsets using one bit per `BlockSize` bytes.
//
// Precondition of insertion, erasure, and lookup: each offset must be a
// multiple of `BlockSize`.
//
// Storage grows with the largest inserted offset, not the number of members.
//
// Moving an object into `*this` leaves the source in an unspecified state.
template <std::uint64_t BlockSize>
    // Requiring at least two bytes per block limits the set to at most
    // 2**63 keys, which fits in the 64-bit `size_type`.
    requires (BlockSize > 1)
class BitmapSet {
public:
    using key_type = std::uint64_t;
    using value_type = key_type;
    using size_type = std::uint64_t;
    using block_size = std::integral_constant<decltype(BlockSize), BlockSize>;

    BitmapSet() = default;

    // Bound reservation growth by the inclusive `maximum_offset`, which need
    // not be block-aligned. Storage is still allocated only when needed.
    explicit constexpr BitmapSet(const key_type maximum_offset)
        : words_{devicefs::terminal::FailFastMaybeCast<std::size_t>(
            ((maximum_offset / BlockSize) >> kWordShift) + 1)} {}

    constexpr BitmapSet(const std::initializer_list<value_type> values) {
        insert_range(values);
    }

    template <std::input_iterator Iterator,
        std::sentinel_for<Iterator> Sentinel>
    constexpr BitmapSet(Iterator first, const Sentinel last) {
        insert(first, last);
    }

    [[nodiscard]] constexpr auto empty() const noexcept -> bool {
        return size_ == 0;
    }

    [[nodiscard]] constexpr auto size() const noexcept -> size_type {
        return size_;
    }

    // The low bit of the first word represents offset zero. Subsequent bits
    // represent consecutive blocks of `BlockSize` bytes.
    [[nodiscard]] constexpr auto storage() const noexcept
        -> std::span<const std::uint64_t> {
        return words_;
    }

    [[nodiscard]] constexpr auto contains(const key_type value) const noexcept
        -> bool {
        const auto bit = block_index(value);
        const auto word = bit >> kWordShift;
        return (word < words_.size()) &&
            ((words_[devicefs::terminal::FailFastMaybeCast<std::size_t>(word)] &
                mask(bit)) != 0);
    }

    constexpr auto insert(const value_type value) -> bool {
        bitmap_set_detail::fast_fail_if_misaligned<BlockSize>(value);
        return insert_aligned(value);
    }

    template <std::input_iterator Iterator,
        std::sentinel_for<Iterator> Sentinel>
    constexpr auto insert(Iterator first, const Sentinel last) -> void {
        for (; first != last; ++first) {
            insert(*first);
        }
    }

    constexpr auto insert_range(std::ranges::input_range auto &&values)
        -> void {
        insert(std::ranges::begin(values), std::ranges::end(values));
    }

    // Insert every block offset in [first, last).
    _Pre_satisfies_(first <= last)
    constexpr auto insert_range(
        const key_type first, const key_type last) -> void {
        if (first > last) [[unlikely]] {
            __fastfail(FAST_FAIL_INVALID_ARG);
        }
        const auto first_bit = block_index(first);
        const auto limit_bit = block_index(last);
        if (first_bit == limit_bit) {
            return;
        }
        const auto last_bit = limit_bit - 1;
        const auto first_word =
            devicefs::terminal::FailFastMaybeCast<std::size_t>(
                first_bit >> kWordShift);
        const auto last_word =
            devicefs::terminal::FailFastMaybeCast<std::size_t>(
                last_bit >> kWordShift);
        if (last_word >= words_.size()) {
            words_.resize(last_word + 1);
        }

        constexpr auto all_bits = std::numeric_limits<std::uint64_t>::max();
        const auto first_mask =
            all_bits << (first_bit & (kBitsPerWord - 1));
        const auto last_mask = all_bits >>
            ((kBitsPerWord - 1) - (last_bit & (kBitsPerWord - 1)));
        size_ += bitmap_set_detail::invoke_with_popcnt(
            [words = std::addressof(words_[0]), first_word, last_word,
                first_mask, last_mask]<class Popcnt> -> size_type {
                const auto insert_bits = [words](
                    const std::size_t index, const std::uint64_t bits) {
                    // `words_` owns a separate allocation, so `word` cannot
                    // alias the membership count `size_`.
                    auto &__restrict word = words[index];
                    const auto count = Popcnt::operator()(bits & ~word);
                    word |= bits;
                    return count;
                };
                if (first_word == last_word) {
                    return insert_bits(first_word, first_mask & last_mask);
                }
                const auto inserted_count = std::ranges::fold_left(
                    std::views::iota(first_word + 1, last_word),
                    insert_bits(first_word, first_mask),
                    [&insert_bits](const size_type count,
                        const std::size_t index) {
                        return count + insert_bits(index, all_bits);
                    });
                return inserted_count + insert_bits(last_word, last_mask);
            });
    }

    constexpr auto erase(const key_type value) noexcept -> size_type {
        if (!contains(value)) {
            return 0;
        }
        const auto bit = value / BlockSize;
        words_[devicefs::terminal::FailFastMaybeCast<std::size_t>(
            bit >> kWordShift)] &= ~mask(bit);
        --size_;
        return 1;
    }

    constexpr auto clear() noexcept -> void {
        words_.clear();
        size_ = 0;
    }

    // Move elements from `source` into this set. Elements that are already
    // present in this set remain in `source`, just as with `std::set::merge`.
    constexpr auto merge(BitmapSet &source) -> void {
        if ((this == std::addressof(source)) || source.empty()) {
            return;
        }
        const auto word_count = source.words_.size();
        if (words_.size() < word_count) {
            words_.resize(word_count);
        }
        const auto transferred_count = bitmap_set_detail::invoke_with_popcnt(
            [this, &source, word_count]<class Popcnt> {
                // Each set's bitmap words are stored in a separate heap
                // allocation, outside either `BitmapSet` object. The
                // self-merge check ensures that the two word arrays are
                // also separate.
                __pragma(warning(push))
                __pragma(warning(disable : 26429, justification :
                    "Nullable pointers `destination_words` and `source_words` "
                    "are required to perform pointer arithmetic."))
                auto *__restrict const destination_words =
                    std::addressof(words_[0]);
                auto *__restrict const source_words =
                    std::addressof(source.words_[0]);
                __pragma(warning(pop))
                auto count = size_type{};
                for (auto index = 0uz; index < word_count; ++index) {
                    const auto source_word = source_words[index];
                    const auto destination_word = destination_words[index];
                    const auto transferred =
                        source_word & ~destination_word;
                    count += Popcnt::operator()(transferred);
                    destination_words[index] =
                        destination_word | source_word;
                    source_words[index] = source_word & destination_word;
                }
                return count;
            });
        size_ += transferred_count;
        source.size_ -= transferred_count;
    }

private:
    friend class MaybeBitmapSet<BlockSize>;

    static constexpr auto kBitsPerWord =
        std::numeric_limits<std::uint64_t>::digits;
    static constexpr auto kWordShift =
        std::countr_zero(devicefs::terminal::CompileTimeCast<
            std::uint64_t, kBitsPerWord>());

    [[msvc::forceinline]]
    _Pre_satisfies_((value % BlockSize) == 0)
    constexpr auto insert_aligned(const value_type value) -> bool {
        const auto bit = value / BlockSize;
        const auto index =
            devicefs::terminal::FailFastMaybeCast<std::size_t>(
                bit >> kWordShift);
        if (index >= words_.size()) {
            words_.resize(index + 1);
        }
        const auto bit_mask = mask(bit);
        const auto previous_word = words_[index];
        const auto inserted = (previous_word & bit_mask) == 0;
        if (inserted) {
            ++size_;
            words_[index] = previous_word | bit_mask;
        }
        return inserted;
    }

    [[nodiscard]] static constexpr auto block_index(const key_type value)
        noexcept -> key_type {
        bitmap_set_detail::fast_fail_if_misaligned<BlockSize>(value);
        return value / BlockSize;
    }

    [[nodiscard]] static constexpr auto mask(const key_type bit) noexcept {
        return std::uint64_t{1} << (bit & (kBitsPerWord - 1));
    }

    ReallocVector<std::uint64_t, true, std::size_t> words_;
    size_type size_ = 0;
};

template <std::uint64_t BlockSize>
class MaybeBitmapSet {
    using value_type = std::uint64_t;
    using set_type = std::set<value_type>;
    using bitmap_set_type = BitmapSet<BlockSize>;
    static_assert(std::is_same_v<
        value_type, typename bitmap_set_type::value_type>);

public:
    explicit MaybeBitmapSet(const value_type maximum_offset)
        : maximum_offset_{maximum_offset} {}

    [[nodiscard]]
    _Pre_satisfies_((value % BlockSize) == 0)
    auto insert(const value_type value) -> bool {
        if (std::holds_alternative<bitmap_set_type>(set_)) {
            return std::get<bitmap_set_type>(set_).insert(value);
        }
        bitmap_set_detail::fast_fail_if_misaligned<BlockSize>(value);
        auto &set = std::get<set_type>(set_);
        if (!set.insert(value).second) {
            return false;
        }
        maybe_convert_to_bitmap();
        return true;
    }

private:
    // Precondition: `set_` holds a non-empty `set_type`.
    auto maybe_convert_to_bitmap() -> void {
        constexpr auto magic_byte_threshold = 5242880u; // 5 MiB
        constexpr auto approximate_bytes_per_node = 32u;
        // This assertion allows most of the divisions in the calculation of
        // `comparison_target` below to be replaced with a shift.
        // If `BlockSize` is also a power of two, the entire calculation can
        // be replaced with a bit shift.
        static_assert(std::has_single_bit(approximate_bytes_per_node));
        constexpr auto magic_size_threshold =
            magic_byte_threshold / approximate_bytes_per_node;

        auto &set = std::get<set_type>(set_);
        if (std::cmp_less(set.size(), magic_size_threshold)) {
            return;
        }
        // The precondition ensures that the set is not empty.
        [[assume(set.rbegin() != set.rend())]];
        const auto comparison_target =
            *set.rbegin() / BlockSize /
            std::numeric_limits<std::uint8_t>::digits /
            approximate_bytes_per_node;
        if (std::cmp_less(set.size(), comparison_target)) {
            return;
        }
        convert_to_bitmap();
    }

    // Precondition: `set_` holds a `set_type`.
    // Postcondition: `set_` holds a `bitmap_set_type`.
    auto convert_to_bitmap() -> void {
        auto &set = std::get<set_type>(set_);
        auto bitmap = bitmap_set_type(maximum_offset_);
        // Every offset in `set` already passed the alignment check in
        // `MaybeBitmapSet::insert`. Calling `insert_aligned` avoids
        // performing a duplicative alignment check.
        const auto first = set.begin();
        for (auto cursor = set.end(); cursor != first;) {
            bitmap.insert_aligned(*--cursor);
        }
        set_.template emplace<bitmap_set_type>(std::move(bitmap));
    }

    value_type maximum_offset_;
    std::variant<set_type, bitmap_set_type> set_;
};

} // namespace devicefs
