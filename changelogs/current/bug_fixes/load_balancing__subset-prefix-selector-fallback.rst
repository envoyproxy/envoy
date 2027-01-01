Fixed a bug in the subset load balancer where a selector's ``fallback_policy`` was ignored when
a longer selector whose sorted keys shared the same prefix was processed first (including
whenever ``allow_redundant_keys`` is enabled).
