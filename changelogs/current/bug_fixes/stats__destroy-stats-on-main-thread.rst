While stats threading is active, stats of deleted scopes and evicted
stats are now destroyed on the main thread. Previously, they could be
destroyed on the last worker thread to clear its stats cache, if that
worker released its copy of the cleanup callback after the main thread
had run it, or on a thread not registered for thread-local storage
that deleted a scope. A dynamic module stats sink snapshot released
off the main thread now drops its stat references on the main thread,
while bootstrap dynamic module stats iterators post potentially last
references to the main thread.  While stats threading is active, any
stat whose last reference is released on another thread is also
deleted on the main thread. During that period, debug builds assert
that stats are destroyed on the main thread, and that the last
reference is released there unless an evictable scope held the stat.
