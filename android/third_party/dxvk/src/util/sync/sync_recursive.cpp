#include "sync_recursive.h"
#include "sync_spinlock.h"

namespace dxvk::sync {

  void RecursiveSpinlock::lockSlow() {
    spin(2000, [this] { return try_lock(); });
  }

}
