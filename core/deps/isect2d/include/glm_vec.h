#pragma once

#include "util/glm.h"  // tangram-es/core/src/util/glm.h

namespace isect2d {

template<>
inline glm::vec2 normalize(const glm::vec2& _v) {
    return glm::normalize(_v);
}

}
