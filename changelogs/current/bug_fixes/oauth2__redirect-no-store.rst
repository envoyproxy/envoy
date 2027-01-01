The OAuth2 filter now sets ``Cache-Control: no-store`` on its redirects to prevent caches from
reusing a redirect from an earlier authentication flow. To restore the previous behavior, set
the runtime guard ``envoy.reloadable_features.oauth2_redirect_no_store`` to ``false``.
