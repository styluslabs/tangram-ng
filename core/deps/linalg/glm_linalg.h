#pragma once

// glm compatibility layer for linalg.h: provides the subset of glm used by tangram-es and explore; included via
//  core/src/util/glm.h when building with linalg
// Differences from glm (call sites must use forms that work with both):
// - matrices are not default initialized to identity: use glm::identity<glm::mat4>() (glm/gtc/matrix_transform.hpp)
// - glm::mat4(1.0) (identity in glm, all elements = 1 in linalg) is a compile error
// - no implicit conversion between float and double vectors, or truncation constructors (e.g. vec2(vec3))
// - no operator* or *= for matrix * matrix or matrix * vector: use glm::matmul() (util/glm.h defines it for glm builds)

// GLM_LINALG_EXACT=1 (default for now): matrix product and inverse() follow glm's order of operations exactly, for
//  bit-identical results when comparing glm and linalg builds; 0: use linalg's versions (rounding differs slightly)
#ifndef GLM_LINALG_EXACT
#define GLM_LINALG_EXACT 1
#endif

#define LINALG_GLM_COMPAT
// no operator* between matrices (component-wise in linalg, matrix product in glm): use glm::matmul()
#define LINALG_FORWARD_COMPATIBLE
#include "linalg.h"
#include <string>
#include <cstdio>

namespace glm
{
    using linalg::vec;
    using linalg::mat;

    using vec2 = vec<float,2>;  using vec3 = vec<float,3>;  using vec4 = vec<float,4>;
    using dvec2 = vec<double,2>;  using dvec3 = vec<double,3>;  using dvec4 = vec<double,4>;
    using ivec2 = vec<int,2>;  using ivec3 = vec<int,3>;  using ivec4 = vec<int,4>;
    using uvec2 = vec<unsigned,2>;  using uvec3 = vec<unsigned,3>;  using uvec4 = vec<unsigned,4>;
    using bvec2 = vec<bool,2>;  using bvec3 = vec<bool,3>;  using bvec4 = vec<bool,4>;
    using i8vec2 = vec<int8_t,2>;  using i8vec3 = vec<int8_t,3>;  using i8vec4 = vec<int8_t,4>;
    using u8vec2 = vec<uint8_t,2>;  using u8vec3 = vec<uint8_t,3>;  using u8vec4 = vec<uint8_t,4>;
    using i16vec2 = vec<int16_t,2>;  using i16vec3 = vec<int16_t,3>;  using i16vec4 = vec<int16_t,4>;
    using u16vec2 = vec<uint16_t,2>;  using u16vec3 = vec<uint16_t,3>;  using u16vec4 = vec<uint16_t,4>;
    using i32vec2 = vec<int32_t,2>;  using u32vec2 = vec<uint32_t,2>;
    using mat2 = mat<float,2,2>;  using mat3 = mat<float,3,3>;  using mat4 = mat<float,4,4>;
    using dmat2 = mat<double,2,2>;  using dmat3 = mat<double,3,3>;  using dmat4 = mat<double,4,4>;

    using linalg::dot;
    using linalg::cross;
    using linalg::length;
    using linalg::length2;
    using linalg::distance;
    using linalg::distance2;
    using linalg::normalize;
    using linalg::min;
    using linalg::max;
    using linalg::clamp;
    using linalg::abs;
    using linalg::floor;
    using linalg::ceil;
    using linalg::round;
    using linalg::transpose;

    // matrix product: glm::matmul() (glm has no named function for it; util/glm.h defines it for glm builds)
#if GLM_LINALG_EXACT
    // glm sums mat * mat columns sequentially (unlike its mat4 * vec4, which mul() matches), so do the same to get
    //  identical results
    namespace detail {
        template<class T, int M> LINALG_INLINE constexpr vec<T,M> glm_mulcol(const mat<T,M,2>& a, const vec<T,2>& b) { return a.x*b.x + a.y*b.y; }
        template<class T, int M> LINALG_INLINE constexpr vec<T,M> glm_mulcol(const mat<T,M,3>& a, const vec<T,3>& b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
        template<class T, int M> LINALG_INLINE constexpr vec<T,M> glm_mulcol(const mat<T,M,4>& a, const vec<T,4>& b) { return a.x*b.x + a.y*b.y + a.z*b.z + a.w*b.w; }
    }
    template<class T, int M, int N> LINALG_INLINE constexpr vec<T,M> matmul(const mat<T,M,N>& a, const vec<T,N>& b) { return linalg::mul(a, b); }
    template<class T, int M, int N> LINALG_INLINE constexpr mat<T,M,2> matmul(const mat<T,M,N>& a, const mat<T,N,2>& b) {
        return {detail::glm_mulcol(a,b.x), detail::glm_mulcol(a,b.y)};
    }
    template<class T, int M, int N> LINALG_INLINE constexpr mat<T,M,3> matmul(const mat<T,M,N>& a, const mat<T,N,3>& b) {
        return {detail::glm_mulcol(a,b.x), detail::glm_mulcol(a,b.y), detail::glm_mulcol(a,b.z)};
    }
    template<class T, int M, int N> LINALG_INLINE constexpr mat<T,M,4> matmul(const mat<T,M,N>& a, const mat<T,N,4>& b) {
        return {detail::glm_mulcol(a,b.x), detail::glm_mulcol(a,b.y), detail::glm_mulcol(a,b.z), detail::glm_mulcol(a,b.w)};
    }
#else
    using linalg::matmul;
#endif

#if GLM_LINALG_EXACT
    // inverse() ported from glm 0.9.9 (func_matrix.inl, MIT license) for identical results; linalg::inverse
    //  uses a different formula, giving different rounding
    template<class T> mat<T,2,2> inverse(const mat<T,2,2>& m) {
        T OneOverDeterminant = T(1) / (+ m[0][0] * m[1][1] - m[1][0] * m[0][1]);
        return mat<T,2,2>(vec<T,2>(+ m[1][1] * OneOverDeterminant, - m[0][1] * OneOverDeterminant),
                          vec<T,2>(- m[1][0] * OneOverDeterminant, + m[0][0] * OneOverDeterminant));
    }

    template<class T> mat<T,3,3> inverse(const mat<T,3,3>& m) {
        T OneOverDeterminant = T(1) / (
            + m[0][0] * (m[1][1] * m[2][2] - m[2][1] * m[1][2])
            - m[1][0] * (m[0][1] * m[2][2] - m[2][1] * m[0][2])
            + m[2][0] * (m[0][1] * m[1][2] - m[1][1] * m[0][2]));
        mat<T,3,3> Inverse;
        Inverse[0][0] = + (m[1][1] * m[2][2] - m[2][1] * m[1][2]) * OneOverDeterminant;
        Inverse[1][0] = - (m[1][0] * m[2][2] - m[2][0] * m[1][2]) * OneOverDeterminant;
        Inverse[2][0] = + (m[1][0] * m[2][1] - m[2][0] * m[1][1]) * OneOverDeterminant;
        Inverse[0][1] = - (m[0][1] * m[2][2] - m[2][1] * m[0][2]) * OneOverDeterminant;
        Inverse[1][1] = + (m[0][0] * m[2][2] - m[2][0] * m[0][2]) * OneOverDeterminant;
        Inverse[2][1] = - (m[0][0] * m[2][1] - m[2][0] * m[0][1]) * OneOverDeterminant;
        Inverse[0][2] = + (m[0][1] * m[1][2] - m[1][1] * m[0][2]) * OneOverDeterminant;
        Inverse[1][2] = - (m[0][0] * m[1][2] - m[1][0] * m[0][2]) * OneOverDeterminant;
        Inverse[2][2] = + (m[0][0] * m[1][1] - m[1][0] * m[0][1]) * OneOverDeterminant;
        return Inverse;
    }

    template<class T> mat<T,4,4> inverse(const mat<T,4,4>& m) {
        T Coef00 = m[2][2] * m[3][3] - m[3][2] * m[2][3];
        T Coef02 = m[1][2] * m[3][3] - m[3][2] * m[1][3];
        T Coef03 = m[1][2] * m[2][3] - m[2][2] * m[1][3];
        T Coef04 = m[2][1] * m[3][3] - m[3][1] * m[2][3];
        T Coef06 = m[1][1] * m[3][3] - m[3][1] * m[1][3];
        T Coef07 = m[1][1] * m[2][3] - m[2][1] * m[1][3];
        T Coef08 = m[2][1] * m[3][2] - m[3][1] * m[2][2];
        T Coef10 = m[1][1] * m[3][2] - m[3][1] * m[1][2];
        T Coef11 = m[1][1] * m[2][2] - m[2][1] * m[1][2];
        T Coef12 = m[2][0] * m[3][3] - m[3][0] * m[2][3];
        T Coef14 = m[1][0] * m[3][3] - m[3][0] * m[1][3];
        T Coef15 = m[1][0] * m[2][3] - m[2][0] * m[1][3];
        T Coef16 = m[2][0] * m[3][2] - m[3][0] * m[2][2];
        T Coef18 = m[1][0] * m[3][2] - m[3][0] * m[1][2];
        T Coef19 = m[1][0] * m[2][2] - m[2][0] * m[1][2];
        T Coef20 = m[2][0] * m[3][1] - m[3][0] * m[2][1];
        T Coef22 = m[1][0] * m[3][1] - m[3][0] * m[1][1];
        T Coef23 = m[1][0] * m[2][1] - m[2][0] * m[1][1];

        vec<T,4> Fac0(Coef00, Coef00, Coef02, Coef03);
        vec<T,4> Fac1(Coef04, Coef04, Coef06, Coef07);
        vec<T,4> Fac2(Coef08, Coef08, Coef10, Coef11);
        vec<T,4> Fac3(Coef12, Coef12, Coef14, Coef15);
        vec<T,4> Fac4(Coef16, Coef16, Coef18, Coef19);
        vec<T,4> Fac5(Coef20, Coef20, Coef22, Coef23);

        vec<T,4> Vec0(m[1][0], m[0][0], m[0][0], m[0][0]);
        vec<T,4> Vec1(m[1][1], m[0][1], m[0][1], m[0][1]);
        vec<T,4> Vec2(m[1][2], m[0][2], m[0][2], m[0][2]);
        vec<T,4> Vec3(m[1][3], m[0][3], m[0][3], m[0][3]);

        vec<T,4> Inv0(Vec1 * Fac0 - Vec2 * Fac1 + Vec3 * Fac2);
        vec<T,4> Inv1(Vec0 * Fac0 - Vec2 * Fac3 + Vec3 * Fac4);
        vec<T,4> Inv2(Vec0 * Fac1 - Vec1 * Fac3 + Vec3 * Fac5);
        vec<T,4> Inv3(Vec0 * Fac2 - Vec1 * Fac4 + Vec2 * Fac5);

        vec<T,4> SignA(+1, -1, +1, -1);
        vec<T,4> SignB(-1, +1, -1, +1);
        mat<T,4,4> Inverse(Inv0 * SignA, Inv1 * SignB, Inv2 * SignA, Inv3 * SignB);

        vec<T,4> Row0(Inverse[0][0], Inverse[1][0], Inverse[2][0], Inverse[3][0]);
        vec<T,4> Dot0(m[0] * Row0);
        T Dot1 = (Dot0.x + Dot0.y) + (Dot0.z + Dot0.w);
        T OneOverDeterminant = T(1) / Dot1;
        return Inverse * OneOverDeterminant;
    }
#else
    using linalg::inverse;
#endif

    template<class A, class B, class T> auto mix(const A& a, const B& b, const T& t) { return linalg::lerp(a, b, t); }
    // glm::mod is x - y*floor(x/y), not fmod (differs for negative x)
    template<class T> T mod(T x, T y) { return x - y*std::floor(x/y); }
    template<class T> constexpr T radians(T deg) { return deg * T(0.01745329251994329576923690768489); }
    template<class T> constexpr T degrees(T rad) { return rad * T(57.295779513082320876798154814105); }

    template<class M> M identity() { return M(linalg::identity); }

    template<class T, int N> T* value_ptr(vec<T,N>& v) { return &v[0]; }
    template<class T, int N> const T* value_ptr(const vec<T,N>& v) { return &v[0]; }
    template<class T, int M, int N> T* value_ptr(mat<T,M,N>& m) { return &m[0][0]; }
    template<class T, int M, int N> const T* value_ptr(const mat<T,M,N>& m) { return &m[0][0]; }

    // gtx/rotate_vector
    template<class T> vec<T,2> rotate(const vec<T,2>& v, T a) {
        T c = std::cos(a), s = std::sin(a);
        return vec<T,2>(v.x*c - v.y*s, v.x*s + v.y*c);
    }
    template<class T> vec<T,3> rotateX(const vec<T,3>& v, T a) {
        T c = std::cos(a), s = std::sin(a);
        return vec<T,3>(v.x, v.y*c - v.z*s, v.y*s + v.z*c);
    }
    template<class T> vec<T,3> rotateY(const vec<T,3>& v, T a) {
        T c = std::cos(a), s = std::sin(a);
        return vec<T,3>(v.x*c + v.z*s, v.y, -v.x*s + v.z*c);
    }
    template<class T> vec<T,3> rotateZ(const vec<T,3>& v, T a) {
        T c = std::cos(a), s = std::sin(a);
        return vec<T,3>(v.x*c - v.y*s, v.x*s + v.y*c, v.z);
    }

    // gtx/transform, gtc/matrix_transform
    template<class T> mat<T,4,4> scale(const vec<T,3>& v) { return linalg::scaling_matrix(v); }
    template<class T> mat<T,4,4> scale(const mat<T,4,4>& m, const vec<T,3>& v) {
        return mat<T,4,4>(m[0]*v[0], m[1]*v[1], m[2]*v[2], m[3]);
    }
    template<class T> mat<T,4,4> translate(const vec<T,3>& v) { return linalg::translation_matrix(v); }
    template<class T> mat<T,4,4> translate(const mat<T,4,4>& m, const vec<T,3>& v) {
        mat<T,4,4> r(m);
        r[3] = m[0]*v[0] + m[1]*v[1] + m[2]*v[2] + m[3];
        return r;
    }

    // right-handed, clip space z in [-1, 1] (glm default)
    template<class T> mat<T,4,4> ortho(T left, T right, T bottom, T top, T zNear, T zFar) {
        mat<T,4,4> r(linalg::identity);
        r[0][0] = T(2)/(right - left);
        r[1][1] = T(2)/(top - bottom);
        r[2][2] = -T(2)/(zFar - zNear);
        r[3][0] = -(right + left)/(right - left);
        r[3][1] = -(top + bottom)/(top - bottom);
        r[3][2] = -(zFar + zNear)/(zFar - zNear);
        return r;
    }

    // linalg versions give the same results as glm's perspectiveRH_NO and lookAtRH
    template<class T> mat<T,4,4> perspective(T fovy, T aspect, T zNear, T zFar) { return linalg::perspective_matrix(fovy, aspect, zNear, zFar); }
    template<class T> mat<T,4,4> lookAt(const vec<T,3>& eye, const vec<T,3>& center, const vec<T,3>& up) { return linalg::lookat_matrix(eye, center, up); }

    // gtx/string_cast (debugging only)
    template<class T, int N> std::string to_string(const vec<T,N>& v) {
        std::string s = "vec" + std::to_string(N) + "(";
        for(int ii = 0; ii < N; ++ii) { s += (ii ? ", " : "") + std::to_string(double(v[ii])); }
        return s + ")";
    }
    template<class T, int M, int N> std::string to_string(const mat<T,M,N>& m) {
        std::string s = "mat" + std::to_string(N) + "x" + std::to_string(M) + "(";
        for(int jj = 0; jj < N; ++jj) { s += (jj ? ", " : "") + to_string(m[jj]); }
        return s + ")";
    }
}
