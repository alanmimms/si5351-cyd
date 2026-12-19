#pragma once

extern "C" {
struct k_mutex;
}

namespace si5351 {
class Si5351Driver;
}  // namespace si5351

namespace shellcmds {
using UiChangeCallback = void (*)();
void registerUiChangeCallback(UiChangeCallback cb);

void registerSi5351ShellDriver(si5351::Si5351Driver &driver);
k_mutex *getSi5351Mutex();

class Si5351LockGuard {
 public:
  Si5351LockGuard();
  ~Si5351LockGuard();

  Si5351LockGuard(const Si5351LockGuard &) = delete;
  Si5351LockGuard &operator=(const Si5351LockGuard &) = delete;

 private:
  k_mutex *mutexPtr;
};

}  // namespace shellcmds
