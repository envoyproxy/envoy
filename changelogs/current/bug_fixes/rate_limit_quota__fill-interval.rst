Fixed the rate limit quota filter ignoring a new token bucket assignment if only the seconds of the
fill interval changed, and not limiting the requests at all if the fill interval was shorter than
one second.
