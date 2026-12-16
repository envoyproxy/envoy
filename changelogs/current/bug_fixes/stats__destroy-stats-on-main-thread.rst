Stats of deleted scopes and evicted stats are now always destroyed on the main thread. Previously,
they could be destroyed on the last worker thread to clear its stats cache, if that worker released
its copy of the cleanup callback after the main thread had run it, or on a thread not registered
for thread-local storage that deleted a scope. Likewise, a dynamic module stats sink snapshot
released off the main thread now drops its stat references on the main thread, as do the bootstrap
dynamic module stats iterators when called off the main thread, and any stat whose last reference
is released on another thread is now deleted on the main thread. While stats threading is active,
debug builds now assert that stats are destroyed on the main thread, and that the last reference to
a stat is released on the main thread unless an evictable scope held the stat.
