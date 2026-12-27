The admin interface now rejects ``POST`` requests that change the state of the server, such as
``/quitquitquit`` and ``/logging``, with a ``403`` response if a web browser sent them on behalf
of another site. Such requests are recognized by the ``Sec-Fetch-Site`` and ``Origin`` headers, so
other clients are not affected. If a browser reaches the admin interface through a plain HTTP
proxy that changes the ``Host`` header, let the proxy keep the original header. This behavior can
be reverted by setting the runtime guard
``envoy.reloadable_features.admin_reject_cross_site_mutations`` to ``false``.
