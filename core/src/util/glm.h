#pragma once

// Include this instead of glm/... headers: provides glm (the subset used by tangram-es and explore) either from
//  linalg.h via the glm compatibility layer (default; TANGRAM_LINALG defined by core/deps/module.mk) or from glm
//  itself (make LINALG=0)

#ifdef TANGRAM_LINALG
#include "linalg/glm_linalg.h"
#else
// zero-initialized vectors and matrices, like linalg's; glm's folder isn't on the include path (glm/glm/... is found
//  through core/deps), so glm can't be included w/o this define
#ifndef GLM_FORCE_CTOR_INIT
#define GLM_FORCE_CTOR_INIT
#endif
#include "glm/glm/glm.hpp"
#include "glm/glm/gtc/matrix_transform.hpp"
#include "glm/glm/gtc/type_precision.hpp"
#include "glm/glm/gtc/type_ptr.hpp"
#include "glm/glm/gtx/norm.hpp"
#include "glm/glm/gtx/rotate_vector.hpp"
#include "glm/glm/gtx/string_cast.hpp"
#include "glm/glm/gtx/transform.hpp"

namespace glm {
// matrix product as a named function (operator* is the matrix product in glm but component-wise in linalg); the
//  linalg compatibility layer provides the same glm::matmul()
template<length_t C, length_t R, typename T, qualifier Q>
vec<R,T,Q> matmul(const mat<C,R,T,Q>& a, const vec<C,T,Q>& b) { return a * b; }
template<length_t C, length_t R, length_t K, typename T, qualifier Q>
mat<C,R,T,Q> matmul(const mat<K,R,T,Q>& a, const mat<C,K,T,Q>& b) { return a * b; }
}
#endif
