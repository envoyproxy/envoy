Fixed a use-after-free in the file system HTTP cache. When the final commit of an insert completed, the
completion callback could destroy the insert context, and the callback then used the destroyed context.
