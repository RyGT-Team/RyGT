#include "prx/libkernel/Semaphore/include/Semaphore.hpp"
#include "prx/libkernel/Time/include/Time.hpp"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>

#include <stdexcept>
#include <string>
#include <utility>

KernelSemaPrivate::KernelSemaPrivate(std::int32_t initCount, std::int32_t maxCount, std::string name, bool isFifo)
 : name(std::move(name)), tokenCount(initCount), maxCount(maxCount), isFifo(isFifo), initCount(initCount) {
}

namespace {

// PERF-RT-186: GT7's job threads sleep on one semaphore. Each signal woke all of them, and each one that took a token or had
// gone away without sleeping at all did so again: 97,500 wake-ups a second in a race, 907 a picture, and after 62 % of them the
// thread ran for less than 5 us, only to find that another one was faster. A signal wakes as many as it has tokens for now.
// RYGT_SEMA_WAKE_ALL=1: all of them, as before.
bool WakesAll() {
 static const bool all = [] {
  const char* env = std::getenv("RYGT_SEMA_WAKE_ALL");
  return env != nullptr && env[0] == '1';
 }();
 return all;
}

// With the lock held, after `added` tokens came in. Nobody sleeps while a token is there for them, so the woken ones and
// those who come past take all that is there: whoever is woken in vain found it taken, and sleeps again. A waiter that needs
// several may be woken for too few of them while another could go on, so then all of them look for themselves.
void WakeWaiters(KernelSema sem, int added) {
 if (sem->largeWaiters != 0 || WakesAll()) {
  sem->condition.NotifyAll();
  return;
 }
 for (int left = std::min(added, sem->waiterCount); left > 0; --left) {
  sem->condition.NotifyOne();
 }
}

}  // namespace

extern "C" {

int APS5_VABI sceKernelCreateSema(KernelSema* sem, const char* name, uint32_t attr, int init, int max, void* opt) {
 (void)opt;
 if (sem == nullptr || name == nullptr || attr > 2 || init < 0 || max <= 0 || init > max) {
  APS5_INVALID_ARG_EX;
 }

 *sem = new KernelSemaPrivate(init, max, std::string(name), attr == 1);
 return KERNEL_SEMA_OK;
}

int APS5_VABI sceKernelPollSema(KernelSema sem, int need) {
 if (sem == nullptr || need <= 0) {
  APS5_INVALID_ARG_EX;
 }

 std::lock_guard lock(sem->mutex);
 if (sem->tokenCount < need) {
  return SCE_KERNEL_ERROR_EBUSY;
 }
 sem->tokenCount -= need;
 return KERNEL_SEMA_OK;
}

int APS5_VABI sceKernelSignalSema(KernelSema sem, int count) {
 if (sem == nullptr || count <= 0) {
  APS5_INVALID_ARG_EX;
 }

 std::lock_guard lock(sem->mutex);
 if (sem->tokenCount + count > sem->maxCount) {
  return SCE_KERNEL_ERROR_EINVAL;
 }
 sem->tokenCount += count;
 WakeWaiters(sem, count);
 return KERNEL_SEMA_OK;
}

int APS5_VABI sceKernelWaitSema(KernelSema sem, int need, KernelUseconds* time) {
 if (sem == nullptr || need <= 0) {
  APS5_INVALID_ARG_EX;
 }

 std::unique_lock lock(sem->mutex);
 ++sem->waiterCount;
 sem->largeWaiters += need > 1;
 struct WaiterGuard {
  KernelSemaPrivate* sem;
  int need;
  ~WaiterGuard() {
   --sem->waiterCount;
   sem->largeWaiters -= need > 1;
   // sceKernelDeleteSema waits until the last one has left.
   if ((sem->deleted && sem->waiterCount == 0) || WakesAll()) sem->condition.NotifyAll();
  }
 } waiterGuard{sem, need};
 const auto generation = sem->cancelGeneration;

 const auto waitStart = std::chrono::steady_clock::now();
 const auto traceWait = [&](bool timedOut) {
  KernelTraceWait_nid_postfix("sema", __builtin_return_address(0), static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - waitStart).count()), timedOut);
 };
 if (time == nullptr) {
  sem->condition.Wait(lock, [&] { return sem->tokenCount >= need || sem->deleted || sem->cancelGeneration != generation; });
  traceWait(false);
  if (sem->deleted) {
   return SCE_KERNEL_ERROR_EACCES;
  }
  if (sem->cancelGeneration != generation) {
   return SCE_KERNEL_ERROR_ECANCELED;
  }
  sem->tokenCount -= need;
  return KERNEL_SEMA_OK;
 }

 const bool acquired = sem->condition.WaitUntil(lock, TimedWait::DeadlineNanos(*time), [&] { return sem->tokenCount >= need || sem->deleted || sem->cancelGeneration != generation; });
 traceWait(!acquired);
 if (sem->deleted) {
  return SCE_KERNEL_ERROR_EACCES;
 }
 if (sem->cancelGeneration != generation) {
  return SCE_KERNEL_ERROR_ECANCELED;
 }
 if (!acquired) {
  return SCE_KERNEL_ERROR_ETIMEDOUT;
 }
 sem->tokenCount -= need;
 return KERNEL_SEMA_OK;
}

int APS5_VABI sceKernelCancelSema(KernelSema sem, int count, int* threads) {
 if (sem == nullptr) {
  APS5_INVALID_ARG_EX;
 }
 std::lock_guard lock(sem->mutex);
 if (count > sem->maxCount) {
  return SCE_KERNEL_ERROR_EINVAL;
 }
 // Every current waiter returns ECANCELED; the count becomes `count`, or the initial count for -1.
 if (threads) *threads = sem->waiterCount;
 sem->tokenCount = count < 0 ? sem->initCount : count;
 ++sem->cancelGeneration;
 sem->condition.NotifyAll();
 return KERNEL_SEMA_OK;
}

int APS5_VABI sceKernelDeleteSema(KernelSema sem) {
 if (sem == nullptr) {
  APS5_INVALID_ARG_EX;
 }

 std::unique_lock lock(sem->mutex);
 sem->deleted = true;
 sem->condition.NotifyAll();
 sem->condition.Wait(lock, [&] { return sem->waiterCount == 0; });
 lock.unlock();
 delete sem;
 return KERNEL_SEMA_OK;
}

}
