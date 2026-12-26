// ============================================================================
// Module: common/ids.h
// Role:   Strongly-typed dense integer identifiers (`PlaceId`, `TransitionId`,
//         `TaskId`, `LockId`, `NetNodeRef`) and sentinel constants (`kInfTime`,
//         `kControlCore`, `kInvalidIndex`) shared across all P-TPN layers.
// ============================================================================

#ifndef PTPN_COMMON_IDS_H
#define PTPN_COMMON_IDS_H

#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>

namespace ptpn
{

inline constexpr std::size_t kInvalidIndex = std::numeric_limits<std::size_t>::max();
inline constexpr int kInfTime = std::numeric_limits<int>::max();
inline constexpr int kControlCore = -1;

// Strongly-typed dense indices for Petri net places, transitions, and lowered
// task/lock ordinals. C++20 defaulted <=>, equality, and hash support keep
// containers and comparisons zero-boilerplate.

/// Dense zero-based index into a petri::Net's place vector.
struct PlaceId
{
    std::size_t value = 0;

    [[nodiscard]] constexpr std::size_t index() const noexcept
    {
        return value;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return value != kInvalidIndex;
    }

    auto operator<=>(const PlaceId &) const = default;
};

/// Dense zero-based index into a petri::Net's transition vector.
struct TransitionId
{
    std::size_t value = 0;

    [[nodiscard]] constexpr std::size_t index() const noexcept
    {
        return value;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return value != kInvalidIndex;
    }

    auto operator<=>(const TransitionId &) const = default;
};

/// Dense zero-based index into LoweringTrace::tasks.
struct TaskId
{
    std::size_t value = 0;

    [[nodiscard]] constexpr std::size_t index() const noexcept
    {
        return value;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return value != kInvalidIndex;
    }

    auto operator<=>(const TaskId &) const = default;
};

/// Dense zero-based ordinal for a shared lock resource.
struct LockId
{
    std::size_t value = 0;

    [[nodiscard]] constexpr std::size_t index() const noexcept
    {
        return value;
    }

    [[nodiscard]] constexpr bool is_valid() const noexcept
    {
        return value != kInvalidIndex;
    }

    auto operator<=>(const LockId &) const = default;
};

inline constexpr PlaceId kInvalidPlace{kInvalidIndex};
inline constexpr TransitionId kInvalidTransition{kInvalidIndex};
inline constexpr TaskId kInvalidTask{kInvalidIndex};
inline constexpr LockId kInvalidLock{kInvalidIndex};

// Tagged reference to either a place or a transition in a Petri net.
struct NetNodeRef
{
    enum class Kind : std::uint8_t
    {
        Place,
        Transition
    };

    Kind kind = Kind::Place;
    std::size_t index = 0;

    [[nodiscard]] static constexpr NetNodeRef of(PlaceId id) noexcept
    {
        return NetNodeRef{Kind::Place, id.value};
    }

    [[nodiscard]] static constexpr NetNodeRef of(TransitionId id) noexcept
    {
        return NetNodeRef{Kind::Transition, id.value};
    }

    [[nodiscard]] constexpr bool is_place() const noexcept
    {
        return kind == Kind::Place;
    }

    [[nodiscard]] constexpr bool is_transition() const noexcept
    {
        return kind == Kind::Transition;
    }

    [[nodiscard]] constexpr PlaceId as_place() const noexcept
    {
        return PlaceId{index};
    }

    [[nodiscard]] constexpr TransitionId as_transition() const noexcept
    {
        return TransitionId{index};
    }

    auto operator<=>(const NetNodeRef &) const = default;
};

} // namespace ptpn

template <> struct std::hash<ptpn::PlaceId>
{
    std::size_t operator()(ptpn::PlaceId id) const noexcept
    {
        return std::hash<std::size_t>{}(id.value);
    }
};

template <> struct std::hash<ptpn::TransitionId>
{
    std::size_t operator()(ptpn::TransitionId id) const noexcept
    {
        return std::hash<std::size_t>{}(id.value);
    }
};

template <> struct std::hash<ptpn::TaskId>
{
    std::size_t operator()(ptpn::TaskId id) const noexcept
    {
        return std::hash<std::size_t>{}(id.value);
    }
};

template <> struct std::hash<ptpn::LockId>
{
    std::size_t operator()(ptpn::LockId id) const noexcept
    {
        return std::hash<std::size_t>{}(id.value);
    }
};

#endif // PTPN_COMMON_IDS_H
