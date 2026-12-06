/*
Copyright (c) 2013-2014 Microsoft Corporation. All rights reserved.
Released under Apache 2.0 license as described in the file LICENSE.

Author: Leonardo de Moura
*/
#pragma once
#include <tuple>
#include <cstring>
#include <type_traits>
#include "runtime/interrupt.h"
#include "util/alloc.h"
#include "kernel/expr.h"
#include "kernel/expr_maps.h"

namespace lean {
/** \brief Cache used by `replace`: maps a (subterm, binder offset) pair to the result of visiting it.

    `replace` only ever inserts keys that are absent and looks keys up, so a flat open-addressing
    table with linear probing is sufficient. Compared to a node-based `std::unordered_map`, it
    performs no allocation per insertion and probes contiguous memory. The first
    `inline_capacity` slots live inside the object, so small traversals do not allocate at all.

    Keys are borrowed: they point into the expression being traversed, which keeps them alive for
    the lifetime of the cache. Values are owned references. */
class replace_cache {
    struct entry {
        lean_object * m_key;    // `nullptr` marks an empty slot
        size_t        m_offset;
        lean_object * m_value;  // owned
    };
    static constexpr unsigned inline_log2_capacity = 5;
    static constexpr size_t   inline_capacity      = size_t(1) << inline_log2_capacity;
    entry *  m_entries = nullptr;  // `nullptr` until the first insertion
    size_t   m_mask    = 0;
    unsigned m_shift   = 0;        // `64 - log2(capacity)`
    size_t   m_size    = 0;
    entry    m_inline[inline_capacity];

    /* Fibonacci hashing: the high bits of the product depend on all bits of the key, which matters
       as objects of the same size are allocated at a fixed stride. */
    static size_t index(lean_object * k, size_t offset, unsigned shift) {
        uint64_t x = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(k)) >> 3) + (static_cast<uint64_t>(offset) << 47);
        return static_cast<size_t>((x * 0x9E3779B97F4A7C15ULL) >> shift);
    }

    static void insert_new(entry * entries, size_t mask, unsigned shift, lean_object * k, size_t offset, lean_object * v) {
        size_t i = index(k, offset, shift);
        while (entries[i].m_key != nullptr)
            i = (i + 1) & mask;
        entries[i].m_key    = k;
        entries[i].m_offset = offset;
        entries[i].m_value  = v;
    }

    static entry * alloc_entries(size_t n) {
        entry * r = lean::allocator<entry>().allocate(n);
        std::memset(static_cast<void *>(r), 0, n * sizeof(entry));
        return r;
    }

    void free_entries(entry * es, size_t n) {
        if (es != m_inline)
            lean::allocator<entry>().deallocate(es, n);
    }

    void grow() {
        size_t old_cap   = m_mask + 1;
        size_t new_cap   = old_cap * 2;
        unsigned shift   = m_shift - 1;
        entry * old      = m_entries;
        entry * entries  = alloc_entries(new_cap);
        for (size_t i = 0; i < old_cap; i++) {
            if (old[i].m_key != nullptr)
                insert_new(entries, new_cap - 1, shift, old[i].m_key, old[i].m_offset, old[i].m_value);
        }
        free_entries(old, old_cap);
        m_entries = entries;
        m_mask    = new_cap - 1;
        m_shift   = shift;
    }

public:
    replace_cache() {}
    replace_cache(replace_cache const &) = delete;
    replace_cache & operator=(replace_cache const &) = delete;
    ~replace_cache() {
        if (m_entries == nullptr)
            return;
        for (size_t i = 0; i <= m_mask; i++) {
            if (m_entries[i].m_key != nullptr)
                lean_dec(m_entries[i].m_value);
        }
        free_entries(m_entries, m_mask + 1);
    }

    /** \brief Return the cached value for `(k, offset)` (borrowed), or `nullptr`. */
    lean_object * find(lean_object * k, size_t offset) const {
        if (m_entries == nullptr)
            return nullptr;
        size_t i = index(k, offset, m_shift);
        while (true) {
            entry const & e = m_entries[i];
            if (e.m_key == k && e.m_offset == offset)
                return e.m_value;
            if (e.m_key == nullptr)
                return nullptr;
            i = (i + 1) & m_mask;
        }
    }

    /** \brief Insert `(k, offset) -> v`; the key must not be present. Takes a new reference to `v`. */
    void insert(lean_object * k, size_t offset, lean_object * v) {
        if (m_entries == nullptr) {
            std::memset(static_cast<void *>(m_inline), 0, sizeof(m_inline));
            m_entries = m_inline;
            m_mask    = inline_capacity - 1;
            m_shift   = 64 - inline_log2_capacity;
        } else if (2 * (m_size + 1) > m_mask + 1) {
            grow();
        }
        lean_inc(v);
        insert_new(m_entries, m_mask, m_shift, k, offset, v);
        m_size++;
    }
};

/** \brief Implementation of `replace`, specialized on the type of the callback so that it can be inlined. */
template<typename F>
class replace_rec_fn {
    replace_cache m_cache;
    F const &     m_f;
    bool          m_use_cache;

    optional<expr> call_f(expr const & e, unsigned offset) {
        if constexpr (std::is_invocable_v<F const &, expr const &, unsigned>) {
            return m_f(e, offset);
        } else {
            return m_f(e);
        }
    }

    expr save_result(expr const & e, unsigned offset, expr r, bool shared) {
        if (shared)
            m_cache.insert(e.raw(), offset, r.raw());
        return r;
    }

    expr apply(expr const & e, unsigned offset) {
        bool shared = false;
        if (m_use_cache && !is_likely_unshared(e)) {
            if (lean_object * r = m_cache.find(e.raw(), offset))
                return expr(r, true);
            shared = true;
        }
        if (optional<expr> r = call_f(e, offset)) {
            /* Callbacks are expected to be cheap when they decide a subterm without recursion and
               leave it unchanged (e.g., a subterm without loose bound variables in `instantiate`):
               evaluating them again on the next occurrence is cheaper than caching the result. */
            bool cache_it = shared && !is_eqp(*r, e);
            return save_result(e, offset, std::move(*r), cache_it);
        } else {
            switch (e.kind()) {
            case expr_kind::Const: case expr_kind::Sort:
            case expr_kind::BVar:  case expr_kind::Lit:
            case expr_kind::MVar:  case expr_kind::FVar:
                return save_result(e, offset, e, shared);
            case expr_kind::MData: {
                expr new_e = apply(mdata_expr(e), offset);
                return save_result(e, offset, update_mdata(e, new_e), shared);
            }
            case expr_kind::Proj: {
                expr new_e = apply(proj_expr(e), offset);
                return save_result(e, offset, update_proj(e, new_e), shared);
            }
            case expr_kind::App: {
                expr new_f = apply(app_fn(e), offset);
                expr new_a = apply(app_arg(e), offset);
                return save_result(e, offset, update_app(e, new_f, new_a), shared);
            }
            case expr_kind::Pi: case expr_kind::Lambda: {
                expr new_d = apply(binding_domain(e), offset);
                expr new_b = apply(binding_body(e), offset+1);
                return save_result(e, offset, update_binding(e, new_d, new_b), shared);
            }
            case expr_kind::Let: {
                expr new_t = apply(let_type(e), offset);
                expr new_v = apply(let_value(e), offset);
                expr new_b = apply(let_body(e), offset+1);
                return save_result(e, offset, update_let(e, new_t, new_v, new_b), shared);
            }
            }
            lean_unreachable();
        }
    }
public:
    replace_rec_fn(F const & f, bool use_cache):m_f(f), m_use_cache(use_cache) {}
    expr operator()(expr const & e) { return apply(e, 0); }
};

/**
   \brief Apply <tt>f</tt> to the subexpressions of a given expression.

   f is invoked for each subexpression \c s of the input expression e.
   In a call <tt>f(s, n)</tt>, n is the scope level, i.e., the number of
   bindings operators that enclosing \c s. The replaces only visits children of \c e
   if f return none_expr. \c f may also take only the subexpression \c s.
*/
template<typename F>
expr replace(expr const & e, F const & f, bool use_cache = true) {
    return replace_rec_fn<F>(f, use_cache)(e);
}

expr replace(expr const & e, std::function<optional<expr>(expr const &, unsigned)> const & f, bool use_cache = true);
expr replace(expr const & e, std::function<optional<expr>(expr const &)> const & f, bool use_cache = true);
}
