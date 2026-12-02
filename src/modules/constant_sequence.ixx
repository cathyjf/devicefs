// SPDX-FileCopyrightText: Copyright 2026 Cathy J. Fitzpatrick <cathy@cathyjf.com>
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.

export module devicefs.constant_sequence;

import std;
import <devicefs/common.h>;
import <devicefs/windows_imports.h>;
import devicefs.allocation;
import devicefs.supervisor.math;
import devicefs.terminal.safecast;

namespace devicefs {

template <class T>
concept IsSequence = requires { std::size(std::declval<T>()); };

template <class T>
concept IsSpecialSequence = requires {
    requires static_cast<bool>(std::remove_cvref_t<T>::kIsSpecialSequence);
};

template <bool NoThrow = false>
[[msvc::forceinline]]
constexpr auto GenericSize(const auto &object) noexcept(NoThrow) {
    if constexpr (IsSequence<decltype(object)>) {
        if constexpr (!NoThrow || noexcept(std::size(object))) {
            return std::size(object);
        } else {
            static_assert(noexcept(object.size_nothrow()),
                "to support a nonthrowing length computation, a sequence must "
                "provide either a nonthrowing `size` or `size_nothrow` member "
                "function");
            return object.size_nothrow();
        }
    } else {
        static_assert(!IsSpecialSequence<decltype(object)>,
            "a special sequence must define a `size` function");
        return 1uz;
    }
}

[[msvc::forceinline]]
constexpr auto GenericData(const auto &object) {
    if constexpr (IsSequence<decltype(object)>) {
        return std::data(object);
    } else {
        return std::addressof(object);
    }
}

export template <std::uint64_t Base = 10,
    std::unsigned_integral T = std::uint64_t>
    requires ((Base >= 2) && (Base <= 36))
class TextualNumber {
public:
    constexpr static auto kIsSpecialSequence = true;

    [[msvc::forceinline]]
    constexpr TextualNumber(const T integer) noexcept :
        integer_{integer},
        digits_{devicefs::math::CountDigits<Base>(integer)} {}

    [[msvc::forceinline]]
    constexpr auto size() const noexcept {
        return digits_;
    }

    [[msvc::forceinline]]
    constexpr auto operator()(auto *const cursor) const noexcept {
        static_assert(sizeof(*cursor) == sizeof(char),
            "textual numbers require one-byte destination elements");
        auto *const first = ByteViewCast<char *>(cursor);
        return std::to_chars(first, first + digits_, integer_, Base).ptr;
    }
private:
    const T integer_;
    const std::uint8_t digits_;
};

template <class T>
class SequenceJoiner {
public:
    [[msvc::forceinline]]
    constexpr SequenceJoiner(T *const cursor) noexcept : cursor_{cursor} {}

    [[msvc::forceinline]]
    constexpr auto operator+(auto &&operand) const noexcept
        requires (IsSpecialSequence<decltype(operand)>) {
        return devicefs::SequenceJoiner{std::invoke(
            std::forward<decltype(operand)>(operand), cursor_)};
    }

    [[msvc::forceinline]]
    constexpr auto operator+(auto &&operand) const noexcept
        requires (!IsSpecialSequence<decltype(operand)>) {
        static_assert(
            sizeof(*GenericData(operand)) == sizeof(*cursor_),
            "source and destination elements must have the same size");
        static_assert(
            std::is_trivially_copyable_v<std::remove_cvref_t<
                decltype(*GenericData(operand))>>,
            "source type must be trivially copyable");
        static_assert(
            std::is_implicit_lifetime_v<std::remove_cvref_t<
                decltype(*cursor_)>>,
            "destination type must be an implicit lifetime type");
        const auto size = GenericSize(operand);
        if (size != 0) {
            std::memcpy(cursor_, GenericData(operand),
                sizeof(*GenericData(operand)) * size);
        }
        return SequenceJoiner{cursor_ + size};
    }

    [[msvc::forceinline]]
    constexpr auto GetCursor() const noexcept {
        return cursor_;
    }
private:
    T *const cursor_;
};

export
[[msvc::forceinline]]
constexpr auto JoinSequences(auto *const buffer, auto &&...args) {
    return (SequenceJoiner{buffer} + ... +
        std::forward<decltype(args)>(args)).GetCursor();
}

template <class Target, class Source>
concept IsNarrowingRequired = requires {
    devicefs::terminal::TryCast(std::declval<Source>(),
        std::declval<Target &>());
};

template <std::integral Target, std::integral Source, bool NoThrow = false>
[[gsl::suppress("26494", justification:
    "Either the `output` variable will be fully written by `TryCast` or an "
    "exception will be thrown by this function. An uninitialized value will "
    "not be returned.")]]
[[msvc::forceinline]]
constexpr auto SafeNarrow(const Source source)
    noexcept (!IsNarrowingRequired<Target, Source> || NoThrow) {
    using NoThrowReturn = decltype([] static {
        if constexpr (NoThrow) {
            return devicefs::math::SafeAugend<Target, true>{};
        } else {
            return std::monostate{};
        }
    }());
    using WrapSafeResult = decltype([][[msvc::forceinline]](const Target result)
        static noexcept {
        if constexpr (NoThrow) {
            return NoThrowReturn{result};
        } else {
            return result;
        }
    });
    if constexpr (IsNarrowingRequired<Target, Source>) {
        /* [[indeterminate]] */ Target output;
        if (!devicefs::terminal::TryCast(source, output)) {
            if constexpr (NoThrow) {
                return NoThrowReturn{Target{}, true};
            } else {
                throw std::bad_alloc{};
            }
        }
        return WrapSafeResult::operator()(output);
    } else {
        return WrapSafeResult::operator()(source);
    }
}

export template <class SizeType = std::size_t, bool NoThrow = false>
[[msvc::forceinline]]
constexpr auto SequenceLength(const auto &...args) noexcept(NoThrow) {
    const auto sum = (devicefs::math::SafeAugend<std::size_t, NoThrow>{} + ... +
        GenericSize<NoThrow>(args));
    if constexpr (NoThrow) {
        if (sum.overflow) {
            return devicefs::math::SafeAugend<SizeType, true>{SizeType{}, true};
        }
    }
    return SafeNarrow<SizeType, decltype(sum.integer), NoThrow>(sum.integer);
}

export template <class SizeType = std::size_t>
[[msvc::forceinline]]
constexpr auto SequenceLengthNoThrow(const auto &...args) noexcept {
    return SequenceLength<SizeType, true>(args...);
}

export template <class... Types>
class DeferredSequence {
public:
    constexpr static auto kIsSpecialSequence = true;

    [[msvc::forceinline]]
    constexpr DeferredSequence(Types &&...args) :
        tuple_{std::forward<Types>(args)...} {}

    template <bool NoThrow = false>
    [[msvc::forceinline]]
    constexpr auto size() const noexcept(NoThrow) {
        return std::apply([] [[msvc::forceinline]] (const auto &...args)
            static noexcept(NoThrow) {
            return SequenceLength<std::size_t, NoThrow>(args...);
        }, tuple_);
    }

    [[msvc::forceinline]]
    constexpr auto size_nothrow() const noexcept {
        return this->template size<true>();
    }

    [[msvc::forceinline]]
    constexpr auto operator()(this auto &&self, auto *const cursor) noexcept {
        return std::apply([cursor] [[msvc::forceinline]] (auto &&...args) {
            return JoinSequences(cursor, std::forward<decltype(args)>(args)...);
        }, std::forward<decltype(self)>(self).tuple_);
    }
private:
    std::tuple<Types...> tuple_;
};

template <class... Types>
DeferredSequence(Types &&...) -> DeferredSequence<Types...>;

export template <class T = std::string>
auto StringFromSequence(auto &&...sequence) {
    const auto length = SequenceLength(sequence...);
    auto string = T{};
    string.resize_and_overwrite(length,
        [&sequence...](auto *const buffer, const auto length) noexcept {
        JoinSequences(buffer, std::forward<decltype(sequence)>(sequence)...);
        return length;
    });
    return string;
}

__pragma(warning(push))
__pragma(warning(disable : 26409, justification:
    "`std::make_unique_for_overwrite` cannot allocate uninitialized bytes "
    "with a specified alignment."))
template <class T>
[[msvc::forceinline]]
auto NewUninitializedHeapAllocation(const std::size_t size) {
    using AlignedDeleter = decltype([] [[msvc::forceinline]]
        (auto *const buffer) static {
        ::operator delete(buffer, std::align_val_t{alignof(T)});
    });
    return std::unique_ptr<T[], AlignedDeleter>{
        static_cast<T *>(::operator new(
            devicefs::math::SafeProduct(sizeof(T), size),
            std::align_val_t{alignof(T)}))};
}
__pragma(warning(pop))

template <class T>
using HeapType = decltype(NewUninitializedHeapAllocation<T>(0uz));

struct ConstantSequenceTag {};

export template <class T, std::size_t InlineCapacity,
    class SizeType = std::size_t>
    requires (std::is_implicit_lifetime_v<T> &&
        std::is_trivially_copyable_v<T> &&
        (InlineCapacity > 0))
__pragma(warning(push))
__pragma(warning(disable : 26490, justification :
    "`reinterpret_cast` is used to provide typed pointers to objects created in "
    "raw storage without needing to retain typed pointers as class members."))
__pragma(warning(disable : 26495, justification :
    "Uninitialized elements are not exposed through the public interface."))
class ConstantSequence : ConstantSequenceTag {
    using HeapType = devicefs::HeapType<T>;
    constexpr static auto layout = [] static consteval noexcept {
        constexpr auto kBytesNeededForStorage = std::max(
            sizeof(HeapType), sizeof(T) * InlineCapacity);
        constexpr auto kSizeBegin =
            devicefs::math::Ceil<kBytesNeededForStorage, alignof(SizeType)>() *
                alignof(SizeType);

        struct Layout {
            std::size_t size_begin = kSizeBegin;
            std::size_t array_bytes = kSizeBegin + sizeof(SizeType);
            std::size_t array_alignment =
                std::max({alignof(T), alignof(HeapType), alignof(SizeType)});
        };
        return Layout{};
    }();
public:
    [[msvc::forceinline]]
    ConstantSequence(auto &&...args) noexcept(sizeof...(args) == 0)
        requires ((!std::is_base_of_v<ConstantSequenceTag,
            std::remove_cvref_t<decltype(args)>>) && ...) {
        const auto &size = SetSize(SequenceLength<SizeType>(args...));
        JoinSequences([this, &size] [[msvc::forceinline]] {
            if (size <= InlineCapacity) {
                return GetInlineStorage();
            } else {
                return (::new (storage_.data()) HeapType{
                    NewUninitializedHeapAllocation<T>(size)})->get();
            }
        }(), std::forward<decltype(args)>(args)...);
    }

    [[msvc::forceinline]]
    ConstantSequence(ConstantSequence &&other) noexcept {
        const auto &size = SetSize(other.size());
        if (size <= InlineCapacity) {
            std::memcpy(GetInlineStorage(), other.GetInlineStorage(),
                sizeof(T) * size);
        } else {
            ::new (storage_.data()) HeapType{std::move(other.GetHeap())};
        }
    }

    ConstantSequence(const ConstantSequence &) = delete;
    auto operator=(const ConstantSequence &) -> ConstantSequence & = delete;
    auto operator=(ConstantSequence &&) -> ConstantSequence & = delete;

    [[msvc::forceinline]]
    auto data() const noexcept -> const T * {
        if (size() <= InlineCapacity) {
            return GetInlineStorage();
        } else {
            return GetHeap().get();
        }
    }

    [[msvc::forceinline]]
    auto size() const noexcept {
        return *std::launder(reinterpret_cast<const SizeType *>(
            storage_.data() + layout.size_begin));
    }

    [[msvc::forceinline]]
    explicit constexpr operator std::span<const T>() const noexcept {
        return {data(), size()};
    }

    [[gsl::suppress("26457", justification:
        "Destructors do not return values.")]]
    [[msvc::forceinline]]
    ~ConstantSequence() {
        if (size() > InlineCapacity) {
            GetHeap().~HeapType();
        }
    }
private:
    [[msvc::forceinline]]
    auto GetInlineStorage(this auto &self) noexcept {
        using Element = std::conditional_t<
            std::is_const_v<std::remove_reference_t<decltype(self)>>,
                const T, T>;
        return std::launder(
            reinterpret_cast<Element *>(self.storage_.data()));
    }

    [[msvc::forceinline]]
    auto GetHeap(this auto &self) noexcept -> decltype(auto) {
        using Element = std::conditional_t<
            std::is_const_v<std::remove_reference_t<decltype(self)>>,
            const HeapType, HeapType>;
        return *std::launder(
            reinterpret_cast<Element *>(self.storage_.data()));
    }

    [[msvc::forceinline]]
    auto SetSize(const SizeType size) noexcept -> decltype(auto) {
        return *::new (storage_.data() + layout.size_begin) SizeType{size};
    }

    alignas(layout.array_alignment) std::array<std::byte, layout.array_bytes>
        storage_;
};

template <class T, auto Size>
class MaterializedExactSequence {
public:
    [[msvc::forceinline]]
    constexpr MaterializedExactSequence(auto &&...sequence)
        noexcept(sizeof...(sequence) == 0) {
        static_assert(SequenceLength(sequence...) == Size);
        if constexpr (Size != 0) {
            devicefs::JoinSequences(
                std::launder(reinterpret_cast<T *>(storage_.data())),
                std::forward<decltype(sequence)>(sequence)...);
        }
    }

    [[msvc::forceinline]]
    constexpr auto data() const noexcept -> const T * {
        if constexpr (Size == 0) {
            return nullptr;
        } else {
            return std::launder(reinterpret_cast<const T *>(storage_.data()));
        }
    }

    [[msvc::forceinline]]
    constexpr static auto size() noexcept {
        return Size;
    }
private:
    alignas(T) std::array<std::byte, sizeof(T) * Size> storage_;
};
__pragma(warning(pop))

// Precondition: the length of `sequence...` is evaluable at compile time.
export template <class T>
constexpr auto MakeExactSequence(auto &&...sequence) {
    constexpr static auto length = SequenceLength(sequence...);
    return MaterializedExactSequence<T, length>{
        std::forward<decltype(sequence)>(sequence)...};
}

template <class U, class T>
concept IsRawArray =
    std::is_array_v<std::remove_reference_t<U>> &&
    std::same_as<
        std::remove_cv_t<
            std::remove_extent_t<std::remove_reference_t<U>>>,
        std::remove_cv_t<T>>;

export template <class T, std::size_t InlineCapacity,
    class SizeType = std::size_t>
class ConstantString : private ConstantSequence<T, InlineCapacity, SizeType> {
    using Base = ConstantSequence<T, InlineCapacity, SizeType>;
public:
    // When this constructor used the abbreviated `auto` template syntax,
    // MSVC failed to inline it at some call sites. Using the longer
    // traditional template syntax instead caused MSVC to inline this
    // constructor at each call site.
    template <class... Args>
    [[msvc::forceinline]]
    explicit ConstantString(Args &&...args) noexcept(sizeof...(args) == 0)
        requires (!IsRawArray<Args, T> && ...) :
        Base{std::forward<Args>(args)..., T{}} {}

    using Base::data;

    [[msvc::forceinline]]
    constexpr auto c_str() const noexcept {
        return data();
    }

    [[msvc::forceinline]]
    constexpr auto size() const noexcept {
        return Base::size() - 1uz;
    }

    [[msvc::forceinline]]
    constexpr auto length(this auto &&self) noexcept {
        return self.size();
    }

    [[msvc::forceinline]]
    constexpr operator wil::zstring_view(this auto &&self) noexcept {
        return {self.data(), self.size()};
    }

    [[msvc::forceinline]]
    constexpr operator std::string_view(this auto &&self) noexcept {
        return {self.data(), self.size()};
    }
};

template <class T>
constexpr auto kIsFixedTextSequence = false;

template <class Character, std::size_t SizeIncludingNull>
class FixedTextSequenceImpl {
public:
    consteval FixedTextSequenceImpl(const Character(&text)[SizeIncludingNull])
        noexcept {
        std::copy_n(text, SizeIncludingNull - 1, storage_.begin());
    }
    constexpr auto data() const noexcept {
        return storage_.data();
    }
    constexpr auto size() const noexcept {
        return std::tuple_size_v<decltype(storage_)>;
    }
    constexpr operator std::basic_string_view<Character>() const noexcept {
        return {data(), size()};
    }
    std::array<Character, SizeIncludingNull - 1> storage_;
};

template <class Character, std::size_t SizeIncludingNull>
constexpr auto kIsFixedTextSequence<FixedTextSequenceImpl<
    Character, SizeIncludingNull>> = true;

export template <class T>
concept FixedTextSequence = kIsFixedTextSequence<T>;

namespace literals {

export template <FixedTextSequenceImpl sequence>
consteval auto operator""_text() noexcept -> const auto & {
    return sequence;
}

} // namespace literals

} // namespace devicefs

template <class T, std::size_t InlineCapacity, class SizeType>
class std::formatter<devicefs::ConstantString<T, InlineCapacity, SizeType>> :
    public std::formatter<std::string_view> {};
