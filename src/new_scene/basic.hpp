#pragma once
#include <cstdint>
#include <limits>

#include "utils/struct.hpp"

constexpr uint16_t k_none = std::numeric_limits<uint16_t>::max();

enum class Kind : uint8_t {
	Group,
	Rect,
	Image,
	Text,
	Ring,
};

// Fixed: size is whatever the user / animation set.
// Fit  : size comes from content (texture size, or children for a layout container).
// Grow : size is assigned by the parent's layout (equal share of the free space,
//        or stretched to the full cross axis).
// Layout never writes a Fixed axis, so animating Fixed sizes never fights layout.
/// @brief How a node derives its size along an axis.
enum class SizeMode : uint8_t {
	Fixed = 0,
	Fit   = 1,
	Grow  = 2,
};

/// @brief Main axis direction of a layout.
enum class Direction : uint8_t {
	Row,
	Column,
};

/// @brief Cross-axis alignment of layout children.
enum class Alignment : uint8_t {
	Start,
	Center,
	End,
	Baseline, // rows only: text baselines on one line, other nodes stand on it; Start in columns
};

/// @brief Main-axis distribution of layout children.
enum class Justify : uint8_t {
	Start,
	Center,
	End,
	SpaceBetween,
};

struct Layout {
	SizeMode  size_mode_{SizeMode::Fixed};
	Direction direction_{Direction::Row};
	Alignment alignment_{Alignment::Start};
	Justify   justify_{Justify::Start};
};

struct Handle {
	uint16_t id_{k_none};
	uint16_t gen_{0};

	/// @brief Returns true if the handles refer to the same node generation.
	constexpr bool operator==(const Handle&) const = default;

	/// @brief Returns true if the handle is non-empty.
	constexpr explicit operator bool() const { return id_ != k_none; }
};

struct Node {
	Frame    frame_{};
	uint16_t gen_{0};

	uint16_t parent_{k_none};
	uint16_t first_{k_none};
	uint16_t last_{k_none};
	uint16_t prev_{k_none};
	uint16_t next_{k_none};

	Kind   kind_{Kind::Rect};
	Layout layout_;
	bool   dirty_{true};

	void reset() {
		frame_ = {};
		dirty_ = false;
	}
};
