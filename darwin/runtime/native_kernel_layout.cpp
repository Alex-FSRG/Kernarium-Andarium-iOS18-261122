// SPDX-License-Identifier: GPL-2.0-or-later
#include "native_kernel_layout.hpp"

#include "host_environment.hpp"
#include "memory/mmu/address_layout.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>

#include <mach/mach.h>
#include <sys/mman.h>
#include <unistd.h>

namespace uml::runtime {
namespace {

struct ProcessWindow final {
	std::mutex mutex;
	std::uintptr_t begin{};
	std::uintptr_t end{};
};

/* Never destroyed: a guest thread can still run when the process ends. */
[[clang::no_destroy]] constinit ProcessWindow process_window;

[[nodiscard]] std::size_t host_page_size() noexcept
{
	return static_cast<std::size_t>(getpagesize());
}

[[nodiscard]] std::uintptr_t align_down(std::uintptr_t value,
	std::size_t alignment) noexcept
{
	return value & ~static_cast<std::uintptr_t>(alignment - 1U);
}

[[nodiscard]] NativeKernelLayout reserved_layout(std::uintptr_t base,
	std::size_t length,
	const NativeKernelLayoutDiagnostics &diagnostics = {}) noexcept
{
	return {
		.load_bias = base -
			static_cast<std::uintptr_t>(DARWIN_UML_NATIVE_LINK_ADDRESS),
		.window_start = base,
		.window_end = base + length,
		.valid = true,
		.reserved = true,
		.diagnostics = diagnostics,
	};
}

/* A window is a multiple of the guest page, the host maps whole host pages,
 * and the reservation is what the host mapped. Returns 0 on overflow. */
[[nodiscard]] std::size_t host_reservation_length(std::size_t length) noexcept
{
	const auto page = host_page_size();
	if (length == 0 ||
	    length > std::numeric_limits<std::size_t>::max() - (page - 1U))
		return 0;
	return (length + page - 1U) & ~(page - 1U);
}

[[nodiscard]] bool valid_window_range(std::uintptr_t base,
	std::size_t reservation, std::size_t page_size,
	std::uintptr_t floor) noexcept
{
	constexpr auto limit =
		static_cast<std::uintptr_t>(DARWIN_UML_GUEST_ADDRESS_LIMIT);
	if (reservation == 0 || (base & (page_size - 1U)) != 0U)
		return false;
	if (base < floor || reservation > limit || base > limit - reservation)
		return false;
	return true;
}

/* Probes free gaps in [range_start, range_end) using vm_region_64, which is
 * available in both macOS and iOS device SDKs. Tries top-packed 16 KiB-aligned
 * hints first so a host with extended virtual addressing keeps the established
 * high envelope even when the very top of the envelope is occupied. If XNU
 * ignores a high hint and answers with a usable low-VA mapping (< 48 GiB),
 * that mapping is retained in `low_candidate` and the high scan stops early. */
[[nodiscard]] void *probe_envelope_gaps(std::uintptr_t range_start,
	std::uintptr_t range_end, std::size_t reservation,
	std::size_t page_size, void *&low_candidate, int &last_errno) noexcept
{
	constexpr auto link_floor =
		static_cast<std::uintptr_t>(DARWIN_UML_NATIVE_LINK_ADDRESS);
	constexpr auto low_floor = static_cast<std::uintptr_t>(
		::uml::memory::minimum_native_address_window_start);
	if (range_end <= range_start || reservation > range_end - range_start)
		return MAP_FAILED;

	const auto try_gap = [&](std::uintptr_t gap_start,
		std::uintptr_t gap_end, bool &stop_scan) noexcept -> void * {
		const auto mask = static_cast<std::uintptr_t>(page_size - 1U);
		if (gap_start > std::numeric_limits<std::uintptr_t>::max() - mask)
			return MAP_FAILED;
		const auto aligned_start = (gap_start + mask) & ~mask;
		const auto aligned_end = align_down(gap_end, page_size);
		if (aligned_end <= aligned_start ||
		    reservation > aligned_end - aligned_start)
			return MAP_FAILED;
		const auto candidate = align_down(aligned_end - reservation, page_size);
		if (candidate < aligned_start)
			return MAP_FAILED;
		errno = 0;
		void *const mapped = mmap(reinterpret_cast<void *>(candidate),
			reservation, PROT_NONE,
			MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
		if (mapped == MAP_FAILED) {
			last_errno = errno;
			if (last_errno == ENOMEM)
				stop_scan = true;
			return MAP_FAILED;
		}
		const auto base = reinterpret_cast<std::uintptr_t>(mapped);
		if (valid_window_range(base, reservation, page_size, link_floor))
			return mapped;
		if (low_candidate == MAP_FAILED &&
		    valid_window_range(base, reservation, page_size, low_floor))
			low_candidate = mapped;
		else
			(void)munmap(mapped, reservation);
		/* XNU placed a hint inside an unoccupied high gap below 48 GiB,
		 * indicating the task's virtual address map does not admit mappings
		 * at or above 48 GiB (for example, without extended virtual
		 * addressing on iOS 18). */
		stop_scan = true;
		return MAP_FAILED;
	};

	vm_address_t cursor = static_cast<vm_address_t>(range_start);
	const vm_address_t limit = static_cast<vm_address_t>(range_end);
	bool stop_scan = false;
	while (cursor < limit && !stop_scan) {
		vm_address_t region = cursor;
		vm_size_t region_size = 0;
		vm_region_basic_info_data_64_t info{};
		mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t object = MACH_PORT_NULL;
		const kern_return_t kr = vm_region_64(mach_task_self(), &region,
			&region_size, VM_REGION_BASIC_INFO_64,
			reinterpret_cast<vm_region_info_t>(&info), &count, &object);
		if (object != MACH_PORT_NULL)
			(void)mach_port_deallocate(mach_task_self(), object);
		if (kr == KERN_INVALID_ADDRESS || region >= limit)
			return try_gap(static_cast<std::uintptr_t>(cursor), range_end,
				stop_scan);
		if (kr != KERN_SUCCESS || region_size == 0)
			return MAP_FAILED;
		if (region > cursor) {
			if (void *const found = try_gap(
				    static_cast<std::uintptr_t>(cursor),
				    static_cast<std::uintptr_t>(region), stop_scan);
			    found != MAP_FAILED)
				return found;
		}
		if (region > std::numeric_limits<vm_address_t>::max() - region_size)
			break;
		const vm_address_t next = region + region_size;
		if (next <= cursor)
			break;
		cursor = next;
	}
	return MAP_FAILED;
}

/* Reserves [end, new_end) where the process's window ends, if the host has it
 * free; nothing is changed otherwise. */
[[nodiscard]] bool extend_reservation(std::uintptr_t end,
	std::uintptr_t new_end) noexcept
{
	const std::size_t length = new_end - end;
	void *const tail = mmap(reinterpret_cast<void *>(end), length, PROT_NONE,
		MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	if (tail == MAP_FAILED)
		return false;
	if (reinterpret_cast<std::uintptr_t>(tail) != end) {
		munmap(tail, length);
		return false;
	}
	return true;
}

} // namespace

NativeKernelPlacement native_kernel_placement(
	std::size_t guest_memory) noexcept
{
#if DARWIN_UML_NATIVE_HIGH_PLACEMENT
	return {MacosNativeKernelGeometry::derive_at(
			guest_memory, DARWIN_UML_MACOS_NATIVE_ADDRESS),
		WindowPlacement::exact};
#else
	/* The same iOS build runs on an Apple silicon Mac in Designed for iPad
	 * mode, where the process is a macOS process: the device window below
	 * the signed iOS envelope is already occupied there, and Darwin answers
	 * the loader's address hint with somewhere else entirely, which the
	 * loader must reject. Placement follows the address space the process
	 * actually has rather than the SDK it was built against.
	 */
	if (::uml::platform::running_ios_app_on_macos()) {
		return {MacosNativeKernelGeometry::derive_at(
				guest_memory, DARWIN_UML_MACOS_NATIVE_ADDRESS),
			WindowPlacement::exact};
	}
	return {DeviceNativeKernelGeometry::derive(guest_memory),
		WindowPlacement::anywhere};
#endif
}

NativeKernelLayout prepare_native_kernel_layout(
	std::size_t guest_memory) noexcept
{
	const auto product = native_kernel_placement(guest_memory);
	const auto &geometry = product.geometry;
	std::fprintf(stderr,
		"native-kernel-layout: stage=geometry guest_bytes=%llu "
		"placement=%s valid=%d start=0x%llx end=0x%llx "
		"length=%llu link=0x%llx ceiling=0x%llx\n",
		static_cast<unsigned long long>(guest_memory),
		product.placement == WindowPlacement::exact ? "exact" : "anywhere",
		geometry.valid ? 1 : 0,
		static_cast<unsigned long long>(geometry.window_start),
		static_cast<unsigned long long>(geometry.window_end),
		static_cast<unsigned long long>(geometry.valid ?
			geometry.window_end - geometry.window_start : 0),
		static_cast<unsigned long long>(DARWIN_UML_NATIVE_LINK_ADDRESS),
		static_cast<unsigned long long>(DARWIN_UML_NATIVE_ADDRESS_CEILING));
	if (!geometry.valid) {
		std::fprintf(stderr,
			"native-kernel-layout: stage=geometry result=invalid "
			"guest_bytes=%llu\n",
			static_cast<unsigned long long>(guest_memory));
		return geometry;
	}
	const auto layout = reserve_process_native_window(
		geometry, product.placement);
	if (!layout.valid) {
		std::fprintf(stderr,
			"native-kernel-layout: stage=reservation result=failed "
			"reason=%s hinted_errno=%d fallback_errno=%d\n",
			layout.diagnostics.failure_reason != nullptr ?
				layout.diagnostics.failure_reason : "unknown",
			layout.diagnostics.hinted_errno,
			layout.diagnostics.fallback_errno);
		NativeKernelLayout failed{};
		failed.reservation_failed = true;
		failed.diagnostics = layout.diagnostics;
		return failed;
	}
	std::fprintf(stderr,
		"native-kernel-layout: stage=reservation result=success "
		"strategy=%s start=0x%llx end=0x%llx bias=0x%llx\n",
		layout.diagnostics.placement_strategy != nullptr ?
			layout.diagnostics.placement_strategy : "unknown",
		static_cast<unsigned long long>(layout.window_start),
		static_cast<unsigned long long>(layout.window_end),
		static_cast<unsigned long long>(layout.load_bias));
	return layout;
}

NativeKernelLayout reserve_process_native_window(
	const NativeKernelLayout &geometry, WindowPlacement placement) noexcept
{
	if (!geometry.valid || geometry.window_end <= geometry.window_start)
		return {};
	const std::size_t length = static_cast<std::size_t>(
		geometry.window_end - geometry.window_start);
	const std::size_t reservation = host_reservation_length(length);
	if (reservation == 0)
		return {};
	std::lock_guard lock{process_window.mutex};
	const bool held = process_window.end != 0;
	/* A window the host places is the window wherever it is; one at an exact
	 * address must be at that address. */
	const bool fits_place = held &&
		(placement == WindowPlacement::anywhere ||
		 process_window.begin == geometry.window_start);
	if (fits_place &&
	    process_window.end - process_window.begin >= length) {
		NativeKernelLayoutDiagnostics diag{};
		diag.geometry_start = geometry.window_start;
		diag.aligned_hint = process_window.begin;
		diag.reservation_length =
			static_cast<std::size_t>(process_window.end - process_window.begin);
		diag.host_page_size = host_page_size();
		diag.placement_strategy = "reused-process-window";
		return reserved_layout(process_window.begin, length, diag);
	}
	if (fits_place && placement == WindowPlacement::exact) {
		const std::uintptr_t new_end = process_window.begin + reservation;
		if (!extend_reservation(process_window.end, new_end)) {
			NativeKernelLayout failed{};
			failed.diagnostics.geometry_start = geometry.window_start;
			failed.diagnostics.aligned_hint = process_window.begin;
			failed.diagnostics.reservation_length = reservation;
			failed.diagnostics.host_page_size = host_page_size();
			failed.diagnostics.hinted_errno = errno;
			failed.diagnostics.failure_reason = "extend-reservation-failed";
			return failed;
		}
		process_window.end = new_end;
		NativeKernelLayoutDiagnostics diag{};
		diag.geometry_start = geometry.window_start;
		diag.aligned_hint = process_window.begin;
		diag.reservation_length = reservation;
		diag.host_page_size = host_page_size();
		diag.placement_strategy = "extended-exact-window";
		return reserved_layout(process_window.begin, length, diag);
	}
	const auto window = reserve_native_kernel_window(geometry, placement);
	if (!window.valid)
		return window;
	/* The new reservation is held first, so a failure above leaves the old
	 * one. The old holds nothing: it was a window for a guest the process no
	 * longer has, handed back or never booted. */
	if (held)
		munmap(reinterpret_cast<void *>(process_window.begin),
			process_window.end - process_window.begin);
	process_window.begin = window.window_start;
	process_window.end = window.window_start + reservation;
	return window;
}

ProcessNativeWindow process_native_window() noexcept
{
	std::lock_guard lock{process_window.mutex};
	return {process_window.begin, process_window.end};
}

NativeKernelLayout reserve_native_kernel_window(
	const NativeKernelLayout &geometry, WindowPlacement placement) noexcept
{
	NativeKernelLayoutDiagnostics diag{};
	if (!geometry.valid || geometry.window_end <= geometry.window_start) {
		diag.failure_reason = "invalid-geometry";
		return {.diagnostics = diag};
	}
	const std::size_t length = static_cast<std::size_t>(
		geometry.window_end - geometry.window_start);
	/* Reserve the window before the guest is brought up so nothing else can
	 * take part of it.
	 *
	 * On Apple arm64 the host page is 16 KiB while the guest page is 4 KiB
	 * and the kernel's fixed stub+shmem tail is 44 KiB (not a multiple of
	 * 16 KiB), so DeviceNativeKernelGeometry::derive() yields a 4 KiB-aligned
	 * window_start (for example 0xDFFFF5000 for 2.5 GiB RAM). XNU's mmap()
	 * always aligns hints and returned addresses to 16 KiB host pages, and
	 * the ELF loader requires a 16 KiB-aligned load_bias.
	 *
	 * For anywhere placement (physical iOS / Simulator), align the hint down
	 * to the host page boundary (which keeps aligned_hint + reservation
	 * packed cleanly against the 62 GiB ceiling) and accept any returned
	 * host-page-aligned window at or above 48 GiB without discarding it.
	 * If the packed hint cannot be honoured at or above 48 GiB, scan free
	 * gaps in [48 GiB, 62 GiB) before falling back to a host-placed window
	 * in [4 GiB, 48 GiB) (used on iOS 18 when extended virtual addressing is
	 * absent). A macOS kernel is built for its exact address and gets no
	 * other.
	 */
	const std::size_t page_size = host_page_size();
	const std::size_t reservation = host_reservation_length(length);
	diag.geometry_start = geometry.window_start;
	diag.reservation_length = reservation;
	diag.host_page_size = page_size;
	if (reservation == 0) {
		diag.failure_reason = "reservation-overflow";
		return {.diagnostics = diag};
	}

	constexpr auto link_floor =
		static_cast<std::uintptr_t>(DARWIN_UML_NATIVE_LINK_ADDRESS);
	constexpr auto envelope_ceiling =
		static_cast<std::uintptr_t>(DARWIN_UML_NATIVE_ADDRESS_CEILING);
	constexpr auto low_floor = static_cast<std::uintptr_t>(
		::uml::memory::minimum_native_address_window_start);

	if (placement == WindowPlacement::exact) {
		diag.aligned_hint = geometry.window_start;
		if (!valid_window_range(geometry.window_start, reservation,
			    page_size, link_floor)) {
			diag.failure_reason = "exact-geometry-unaligned-or-out-of-range";
			return {.diagnostics = diag};
		}
		errno = 0;
		void *const reserved = mmap(
			reinterpret_cast<void *>(geometry.window_start), reservation,
			PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
		diag.hinted_errno = errno;
		if (reserved == MAP_FAILED) {
			diag.failure_reason = "exact-mmap-failed";
			errno = diag.hinted_errno;
			return {.diagnostics = diag};
		}
		const auto base = reinterpret_cast<std::uintptr_t>(reserved);
		diag.hinted_address = base;
		if (base != geometry.window_start) {
			(void)munmap(reserved, reservation);
			diag.failure_reason = "exact-address-unavailable";
			errno = diag.hinted_errno;
			return {.diagnostics = diag};
		}
		diag.placement_strategy = "exact";
		return reserved_layout(base, length, diag);
	}

	std::uintptr_t aligned_hint = align_down(geometry.window_start, page_size);
	if (aligned_hint < link_floor)
		aligned_hint = link_floor;
	diag.aligned_hint = aligned_hint;

	std::fprintf(stderr,
		"native-kernel-layout: stage=mmap-begin geometry_start=0x%llx "
		"aligned_hint=0x%llx reservation=0x%llx host_page=%llu "
		"guest_page=%llu placement=anywhere\n",
		static_cast<unsigned long long>(geometry.window_start),
		static_cast<unsigned long long>(aligned_hint),
		static_cast<unsigned long long>(reservation),
		static_cast<unsigned long long>(page_size),
		static_cast<unsigned long long>(DARWIN_UML_GUEST_PAGE_SIZE));

	errno = 0;
	void *const hinted = mmap(reinterpret_cast<void *>(aligned_hint),
		reservation, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
	diag.hinted_errno = errno;
	const bool hinted_failed = hinted == MAP_FAILED;
	const auto hinted_address = hinted_failed ? std::uintptr_t{0} :
		reinterpret_cast<std::uintptr_t>(hinted);
	diag.hinted_address = hinted_address;

	std::fprintf(stderr,
		"native-kernel-layout: stage=mmap-hinted result=%s "
		"address=0x%llx errno=%d errno_text=%s aligned_match=%d\n",
		hinted_failed ? "MAP_FAILED" : "mapped",
		static_cast<unsigned long long>(hinted_address),
		diag.hinted_errno,
		hinted_failed ? std::strerror(diag.hinted_errno) : "n/a",
		!hinted_failed && hinted_address == aligned_hint ? 1 : 0);

	/* Fast path: XNU honored the host-page-aligned hint or placed the window
	 * anywhere at or above the 48 GiB link address (for example, iOS 18 with
	 * extended virtual addressing or iOS 27's high virtual range). */
	if (!hinted_failed &&
	    valid_window_range(hinted_address, reservation, page_size, link_floor)) {
		diag.placement_strategy = hinted_address == aligned_hint ?
			"hint-aligned-in-envelope" : "hint-relocated-above-link";
		return reserved_layout(hinted_address, length, diag);
	}

	/* Keep a usable low-VA mapping (< 48 GiB, >= 4 GiB) as a fallback while we
	 * check whether another free gap exists inside [48 GiB, 62 GiB). */
	void *low_candidate = MAP_FAILED;
	if (!hinted_failed) {
		if (valid_window_range(hinted_address, reservation, page_size,
			    low_floor)) {
			low_candidate = hinted;
		} else {
			(void)munmap(hinted, reservation);
		}
	}

	int gap_errno = 0;
	void *const high_gap = probe_envelope_gaps(link_floor, envelope_ceiling,
		reservation, page_size, low_candidate, gap_errno);
	if (high_gap != MAP_FAILED) {
		if (low_candidate != MAP_FAILED)
			(void)munmap(low_candidate, reservation);
		const auto base = reinterpret_cast<std::uintptr_t>(high_gap);
		diag.fallback_address = base;
		diag.placement_strategy = "envelope-gap-probe";
		return reserved_layout(base, length, diag);
	}

	if (low_candidate == MAP_FAILED) {
		errno = 0;
		void *const fallback = mmap(nullptr, reservation, PROT_NONE,
			MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
		diag.fallback_errno = errno;
		if (fallback != MAP_FAILED) {
			const auto fallback_address =
				reinterpret_cast<std::uintptr_t>(fallback);
			diag.fallback_address = fallback_address;
			if (valid_window_range(fallback_address, reservation, page_size,
				    link_floor)) {
				diag.placement_strategy = "unhinted-above-link";
				return reserved_layout(fallback_address, length, diag);
			}
			if (valid_window_range(fallback_address, reservation, page_size,
				    low_floor)) {
				low_candidate = fallback;
			} else {
				(void)munmap(fallback, reservation);
			}
		}
	} else {
		diag.fallback_address = reinterpret_cast<std::uintptr_t>(low_candidate);
	}

	if (low_candidate != MAP_FAILED) {
		const auto base = reinterpret_cast<std::uintptr_t>(low_candidate);
		diag.placement_strategy = "low-va-below-link";
		std::fprintf(stderr,
			"native-kernel-layout: stage=mmap-fallback result=accepted-low-va "
			"base=0x%llx end=0x%llx bias=0x%llx\n",
			static_cast<unsigned long long>(base),
			static_cast<unsigned long long>(base + reservation),
			static_cast<unsigned long long>(base - link_floor));
		return reserved_layout(base, length, diag);
	}

	if (diag.fallback_errno == 0 && gap_errno != 0)
		diag.fallback_errno = gap_errno;
	if (diag.fallback_errno != 0 || diag.hinted_errno != 0) {
		diag.failure_reason = "host-mmap-failed";
	} else if (diag.fallback_address != 0 || diag.hinted_address != 0) {
		const auto rejected = diag.fallback_address != 0 ?
			diag.fallback_address : diag.hinted_address;
		if ((rejected & (page_size - 1U)) != 0U)
			diag.failure_reason = "host-page-misaligned";
		else if (rejected < low_floor)
			diag.failure_reason = "below-4gib-floor";
		else
			diag.failure_reason = "above-guest-address-limit";
	} else {
		diag.failure_reason = "reservation-unavailable";
	}
	errno = diag.fallback_errno != 0 ? diag.fallback_errno : diag.hinted_errno;
	return {.diagnostics = diag};
}

NativeKernelLayoutScope::NativeKernelLayoutScope(
	const NativeKernelLayout &layout) noexcept
{
	if (!layout.valid)
		return;
	entered_ = ::uml::memory::configure_native_address_window(
		layout.window_start, layout.window_end);
}

NativeKernelLayoutScope::~NativeKernelLayoutScope()
{
	if (entered_)
		::uml::memory::reset_native_address_window();
}

} // namespace uml::runtime
