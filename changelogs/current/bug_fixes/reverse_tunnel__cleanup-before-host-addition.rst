Fixed the reverse connection cluster's cleanup racing the addition of a new host. A cleanup that
ran before the host's addition could remove it before its connection pool took a handle on it,
leave it in the host set after removing it, or add it to the host set twice.
