Changed the ``jwt_authn`` filter's
:ref:`extract_only_without_validation <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.ExtractOnlyWithoutValidation>`
requirement to never remove the JWT from the request, even when the provider's ``forward`` is
``false``. Removing a token only makes sense after it has been verified; removing an unverified one
could make a later requirement see it as missing and let an invalid token through. This is guarded
by the runtime flag
``envoy.reloadable_features.jwt_authn_extract_only_forwards_unverified_claims`` (default ``true``);
setting it to ``false`` restores the previous behavior.
