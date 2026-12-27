#ifndef CORE_OWNED_H__
#define CORE_OWNED_H__

/*
 * A DESCRIPTOR CORE MAKES FOR ITSELF IS NOT A MODULE'S DEBT.
 *
 * SandboxGuard records what a module opens and, at the module boundary, closes
 * what the module still owes. Core's headers are compiled into every image,
 * so a descriptor core makes for its own machinery passes the same hooks as
 * one the module opened, and unmarked it is booked as the module's: the guard
 * then closes it under the core object that still holds its number. For the
 * pool's wake eventfd that is a last wake written to a closed number, and a
 * completion thread that never leaves its wait.
 *
 * CoreOwned is the mark. While one stands on a thread, SandboxRegistry records
 * nothing made on that thread. Stand one around the call that makes the
 * descriptor and nothing else: never around a call into a module, whose
 * descriptors are exactly what the guard is for. Core closes what it made at
 * the end of that thing's own lifetime; the close hook finds no entry for it
 * and still reports the handle released.
 *
 * Per thread and per image: the hooks and the core code of one image share
 * the count, and no other image reads it.
 */
namespace ETCS {

struct CoreOwned
{
    CoreOwned()  noexcept { ++depth(); }
    ~CoreOwned() noexcept { --depth(); }
    CoreOwned(const CoreOwned&)            = delete;
    CoreOwned& operator=(const CoreOwned&) = delete;

    static bool standing() noexcept { return depth() != 0; }

private:
    static int& depth() noexcept { thread_local int d = 0; return d; }
};

} // namespace ETCS

#endif
