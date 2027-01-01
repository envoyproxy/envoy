Removed the undefined behavior of passing plain signed ``char`` values to ``<ctype.h>``
classification functions (``isalpha``, ``isdigit``, ``isspace``, ...) for bytes >= 0x80, which the
standard does not define and which reads out of bounds on libcs without padded ctype tables (musl
and others). The remaining 11 call sites that classify attacker- or external-data-controlled bytes
— the Redis proxy codec, the default header validator's path normalizer, the AWS canonicalization,
the HTTP/1 proper-case header formatter and the file-path datasource check — now use the
well-defined ``absl::ascii_*`` helpers. Behavior is unchanged on glibc.
