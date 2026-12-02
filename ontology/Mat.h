#ifndef ONTOLOGY_MAT_H__
#define ONTOLOGY_MAT_H__

#include <cstdint>
#include <cmath>
#include <vector>

// ---------------------------------------------------------------------------
// Mat<R, C, T> — a matrix, with its shape in its type.
//
// NOT A FAMILY, the same way Point2D/Rect2D/Point3D are not: this is
// vocabulary. A family is something an entity can BE; this is something a
// value can have. A transform is the Relational family (ontology/Relational.h),
// and a matrix is one way a relation is written down -- the ink, not the law.
// A different claim entirely from "here are R*C floats and how to multiply them".
//
// THE SHAPE IS IN THE TYPE, WHICH IS WHERE THE CONSTRAINT LIVES. An n-by-m
// may multiply an m-by-p and nothing else, and the interesting thing about
// that rule is that it needs no runtime check and no assertion: operator*
// below takes a Mat<C, P>, so the shared inner dimension is the only thing it
// will bind to. A mismatched product is a type error at the call site, with
// the two shapes named in the message.
//
// ROW-MAJOR, stated because a matrix library that does not say is a matrix
// library you have to read. at(r, c) is the only accessor, so nothing outside
// this file depends on the choice.
//
// WHY A TEMPLATE RATHER THAN A 4x4. Because the chain is the point (a stage's
// Targets, Relational.h): a stage that takes n rows and yields m is a step in a pipeline
// whose ends have to agree, and a fixed 4x4 could express neither a
// projection that drops a dimension nor a chain that widens one. The 4x4 is
// the common case, named below, not the only one.
//
// WHY THE ELEMENT IS A PARAMETER. Nothing in the rule above is about floats:
// the shared dimension is the signature whatever stands in the cells. The
// product only ever does two things -- multiply a pair, accumulate along the
// shared dimension -- so those are the element's SEMIRING (a policy, below),
// and the float semiring (*, +) is the default: every Mat<R, C> that existed
// before this parameter is still exactly what it was, bit for bit.
//
// The data channel is the case that needed it. x typed input rows, c wide
// (Mat<x, c, Buffer>), times a mapping whose m columns are work functions
// (Mat<c, m, WorkFn>), is the x-by-m grid of invocations: multiply is APPLY
// (a row's columns bound to a function's typed arguments), accumulate is
// SEQUENCE (in order -- the trace's own). The shared dimension c is the typed
// input both sides must agree on, refused before the first row as a
// mismatched product is refused before it compiles.
// ---------------------------------------------------------------------------

// The float semiring: what operator* has always meant. A semiring for another
// element type states the same three things: a zero to start a cell from, how
// two elements multiply, and how a product accumulates into the cell.
template <typename T>
struct ArithmeticSemiring
{
    static T    zero()                         { return T{}; }
    static T    times(const T& a, const T& b)  { return a * b; }
    static void plus(T& acc, const T& p)       { acc += p; }
    // A product known to add nothing is skipped (the float case's zero test).
    static bool absorbs(const T& a)            { return a == T{}; }
};

template <uint32_t R, uint32_t C, typename T = float>
struct Mat
{
    static constexpr uint32_t rows = R;
    static constexpr uint32_t cols = C;
    using element = T;

    T v[R * C] = {};

    T&       at(uint32_t r, uint32_t c)       { return v[r * C + c]; }
    const T& at(uint32_t r, uint32_t c) const { return v[r * C + c]; }

    // Square only, and the compiler enforces it rather than a comment: a
    // non-square identity is not a thing that exists.
    static Mat Identity()
    {
        static_assert(R == C, "Identity is only defined for a square matrix");
        Mat m;
        for (uint32_t i = 0; i < R; ++i) m.at(i, i) = T(1);
        return m;
    }

    /*
     * n-by-m times m-by-p yields n-by-p, and THE SHARED DIMENSION IS THE
     * SIGNATURE. The right operand is a Mat<C, P>: C is this matrix's own
     * column count, so the only matrices that bind here are the ones whose
     * row count already agrees. That is the whole of the constraint, and it
     * costs nothing at runtime because it was never a runtime question.
     */
    template <uint32_t P, typename S = ArithmeticSemiring<T>>
    Mat<R, P, T> operator*(const Mat<C, P, T>& rhs) const { return Multiply<P, S>(rhs); }

    template <uint32_t P, typename S = ArithmeticSemiring<T>>
    Mat<R, P, T> Multiply(const Mat<C, P, T>& rhs) const
    {
        Mat<R, P, T> out;
        for (uint32_t i = 0; i < R * P; ++i) out.v[i] = S::zero();
        for (uint32_t r = 0; r < R; ++r)
            for (uint32_t k = 0; k < C; ++k)
            {
                const T& a = at(r, k);
                if (S::absorbs(a)) continue;
                for (uint32_t c = 0; c < P; ++c) S::plus(out.at(r, c), S::times(a, rhs.at(k, c)));
            }
        return out;
    }

    bool operator==(const Mat& o) const
    {
        for (uint32_t i = 0; i < R * C; ++i) if (!(v[i] == o.v[i])) return false;
        return true;
    }
};

// ---------------------------------------------------------------------------
// MatRows<C, T> -- a matrix whose ROW COUNT is not known until the rows arrive.
//
// The data dimension of a stream: a query's rows, a stored matrix read from a
// file. C stays in the type, because C is the side that has to agree with
// what consumes the rows -- the causal shape, checked before anything runs.
// Only x, the count, is open, and it is the one dimension nothing is checked
// against. Rows are appended in the order they arrive; that order is kept.
// ---------------------------------------------------------------------------
template <uint32_t C, typename T = float>
struct MatRows
{
    static constexpr uint32_t cols = C;
    using element = T;

    std::vector<T> v;

    uint32_t rows() const { return static_cast<uint32_t>(v.size() / C); }
    T&       at(uint32_t r, uint32_t c)       { return v[static_cast<size_t>(r) * C + c]; }
    const T& at(uint32_t r, uint32_t c) const { return v[static_cast<size_t>(r) * C + c]; }

    // One row, whole: exactly C values, or nothing is appended.
    template <typename It>
    bool AppendRow(It first, It last)
    {
        if (static_cast<size_t>(last - first) != C) return false;
        v.insert(v.end(), first, last);
        return true;
    }

    // x-by-c times c-by-p: x-by-p, the same rule with the open dimension on
    // the outside where it constrains nothing.
    template <uint32_t P, typename S = ArithmeticSemiring<T>>
    MatRows<P, T> Multiply(const Mat<C, P, T>& rhs) const
    {
        MatRows<P, T> out;
        out.v.assign(static_cast<size_t>(rows()) * P, S::zero());
        for (uint32_t r = 0; r < rows(); ++r)
            for (uint32_t k = 0; k < C; ++k)
            {
                const T& a = at(r, k);
                if (S::absorbs(a)) continue;
                for (uint32_t c = 0; c < P; ++c) S::plus(out.at(r, c), S::times(a, rhs.at(k, c)));
            }
        return out;
    }
};

// The common case, named because most of the pipeline is affine 3D and
// spelling Mat<4,4> at every site would say less than this does.
using Matrix4 = Mat<4, 4>;

#endif
