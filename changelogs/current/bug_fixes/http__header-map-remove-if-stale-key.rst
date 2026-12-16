Fixed a stale lookup key in the HTTP header map after ``removeIf()`` removed the first of several
headers with the same name while keeping others. Later lookups of that name could read freed
memory. No built-in caller removes headers this way.
