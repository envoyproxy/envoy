An in-place listener update now releases the previous listener version once every worker has moved
to the new version when it has no filter chains or addresses to drain, instead of holding it for the
drain time.
