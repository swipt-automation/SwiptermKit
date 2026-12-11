// Apple's hook for hardening assertions that observe rather than terminate: a fault report without a crash, once per
// call site.
#include <atomic>
#include <cerrno>
#include <cstdint>

extern "C" int os_fault_with_payload(uint32_t reason_namespace, uint64_t reason_code, void *payload,
                                     uint32_t payload_size, const char *reason_string, uint64_t reason_flags);

namespace {

constexpr uint32_t reason_namespace = 48;
constexpr uint64_t reason_code = 0x1000000000000000;
constexpr uint64_t reason_flag_security_sensitive = 0x1000;
constexpr unsigned call_site_limit = 16;

enum : int { idle, busy, disabled };

std::atomic<int> state{idle};
const void *call_sites[call_site_limit];
unsigned call_site_count;

} // namespace

namespace std {
inline namespace __1 {

[[gnu::visibility("default")]] void __internal_log_hardening_failure(const char *message) noexcept {
    const void *call_site = __builtin_extract_return_addr(__builtin_return_address(0));
    int expected = idle;
    if (!state.compare_exchange_strong(expected, busy, std::memory_order_acq_rel)) {
        return;
    }
    if (call_site_count == call_site_limit) {
        state.store(disabled, std::memory_order_release);
        return;
    }
    for (unsigned index = 0; index < call_site_count; ++index) {
        if (call_sites[index] == call_site) {
            state.store(idle, std::memory_order_release);
            return;
        }
    }
    call_sites[call_site_count++] = call_site;
    int next = idle;
    if (os_fault_with_payload(reason_namespace, reason_code, nullptr, 0, message, reason_flag_security_sensitive) != 0 &&
        errno != EBUSY) {
        next = disabled;
    }
    state.store(next, std::memory_order_release);
}

} // namespace __1
} // namespace std
