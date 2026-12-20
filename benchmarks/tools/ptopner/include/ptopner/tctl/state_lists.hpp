#pragma once

#include "ptopner/types.hpp"

namespace ptopner {

marking_to_marking* intersection_set(marking_to_marking* x, marking_to_marking* y);
marking_to_marking* union_set(marking_to_marking* x, marking_to_marking* y);
marking_to_marking* complementary_set(marking_to_marking* x, marking_to_marking* y);

}  // namespace ptopner
