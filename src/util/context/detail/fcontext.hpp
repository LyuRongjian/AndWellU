#pragma once

// Minimal vendored fork of the fcontext primitives from Boost.Context
// (copyright Oliver Kowalke 2009, Edward Nevill 2015; distributed under the
// Boost Software License 1.0). The AArch64 assembly in ../asm/ is kept
// verbatim; only namespacing and macros were adapted. The ABI, stack layout
// and API primitives (fcontext_t / transfer_t / make_fcontext /
// jump_fcontext / ontop_fcontext) are unchanged.

#include <cstddef>
#include <cstdint>

namespace context
{
namespace detail
{
typedef void* fcontext_t;

struct transfer_t
{
	fcontext_t fctx;
	void* data;
};

// Implemented in ../asm/*.S (plain C symbols, matching the assembly exactly)
extern "C"
{
	transfer_t jump_fcontext(fcontext_t const to, void* vp);
	fcontext_t make_fcontext(void* sp, std::size_t size, void (*fn)(transfer_t));
	transfer_t ontop_fcontext(fcontext_t const to, void* vp, transfer_t (*fn)(transfer_t));
}
} // namespace detail
} // namespace context
