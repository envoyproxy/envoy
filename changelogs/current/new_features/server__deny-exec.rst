Added the :option:`--deny-exec` command line option. On Linux, the Envoy process gives up the ability to
execute programs and to gain privileges at startup, using Landlock and ``no_new_privs``. Envoy does not
start if the kernel does not support it. This is hardening and not a security boundary.
