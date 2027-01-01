The default UUID request ID extension and stream ID provider now require eight hexadecimal digits
at the start of an ID for sampling. Prefixes containing whitespace, a ``0x`` marker, or an embedded
NUL byte no longer produce a sampling value.
