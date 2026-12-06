#pragma once

#include <atomic>
#include <cstdint>
#if !defined(_WIN32)
#include <pthread.h>
#endif

#include "../com/com_include.h"
#include "../util_likely.h"

namespace dxvk::sync {

  inline uintptr_t fastThreadId() {
#if defined(__aarch64__) && defined(__ANDROID__)
    uintptr_t tp;
    __asm__("mrs %0, tpidr_el0" : "=r"(tp));
    return tp ? tp : 1u;
#elif !defined(_WIN32)
    uintptr_t id = reinterpret_cast<uintptr_t>(::pthread_self());
    return id ? id : 1u;
#else
    return static_cast<uintptr_t>(::GetCurrentThreadId());
#endif
  }

  /**
   * \brief Recursive spinlock
   * 
   * Implements a spinlock that can be acquired
   * by the same thread multiple times.
   * Hot uncontended lock/unlock paths are inlined using
   * hardware TLS/thread-id to avoid NDK emutls overhead.
   */
  class RecursiveSpinlock {

  public:

    inline void lock() {
      if (unlikely(!try_lock()))
        lockSlow();
    }

    inline void unlock() {
      if (likely(m_counter == 0))
        m_owner.store(0u, std::memory_order_release);
      else
        m_counter -= 1;
    }

    inline bool try_lock() {
      uintptr_t threadId = fastThreadId();
      uintptr_t expected = 0u;

      if (likely(m_owner.compare_exchange_weak(
            expected, threadId, std::memory_order_acquire, std::memory_order_relaxed)))
        return true;

      if (expected != threadId)
        return false;

      m_counter += 1;
      return true;
    }

  private:

    void lockSlow();

    std::atomic<uintptr_t> m_owner   = { 0u };
    uint32_t               m_counter = { 0u };
    
  };

}
