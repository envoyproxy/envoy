Fixed the persistent DNS cache recording when an entry was resolved using the monotonic clock, which
does not survive a reboot. The time is now recorded as wall-clock time, so the age of an entry
loaded from the cache is correct. Entries written by earlier versions are loaded as expired.
