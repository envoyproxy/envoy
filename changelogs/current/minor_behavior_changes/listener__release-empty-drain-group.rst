An in-place listener update now releases the previous listener version on the next event loop when
it has no filter chains or addresses to drain, instead of holding it for the drain time.
