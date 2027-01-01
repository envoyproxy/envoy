The HTML pages of the admin interface now have a ``Content-Security-Policy`` header. Browsers run
only the scripts that belong to the page, and only pages from the same origin can show the admin
pages in a frame. This behavior can be reverted by setting the runtime guard
``envoy.reloadable_features.admin_html_content_security_policy`` to ``false``.
