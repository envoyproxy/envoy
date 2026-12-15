Stats of deleted scopes and evicted stats are now always destroyed on the main thread. Previously,
they could be destroyed on the last worker thread to clear its stats cache, if that worker released
its copy of the cleanup callback after the main thread had run it, or on a thread not registered
for thread-local storage that deleted a scope. Likewise, a dynamic module stats sink snapshot
released off the main thread now drops its stat references on the main thread. Debug builds now
assert that stats are destroyed on the main thread while stats threading is active.
