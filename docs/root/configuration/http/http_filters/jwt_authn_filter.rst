.. _config_http_filters_jwt_authn:

JWT Authentication
==================

This HTTP filter can be used to verify JSON Web Token (JWT). It will verify its signature, audiences and issuer. It will also check its time restrictions, such as expiration and nbf (not before) time. If the JWT verification fails, its request will be rejected. If the JWT verification succeeds, its payload can be forwarded to the upstream for further authorization if desired.

JWKS is needed to verify JWT signatures. They can be specified in the filter config or can be fetched remotely from a JWKS server.

Following are supported JWT alg:

.. code-block::

   ES256, ES384, ES512,
   HS256, HS384, HS512,
   RS256, RS384, RS512,
   PS256, PS384, PS512,
   EdDSA

Configuration
-------------

* This filter should be configured with the type URL ``type.googleapis.com/envoy.extensions.filters.http.jwt_authn.v3.JwtAuthentication``.
* :ref:`v3 API reference <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.JwtAuthentication>`

This HTTP :ref:`filter config <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.JwtAuthentication>` has two fields:

* Field ``providers`` specifies how a JWT should be verified, such as where to extract the token, where to fetch the public key (JWKS) and where to output its payload.
* Field ``rules`` specifies matching rules and their requirements. If a request matches a rule, its requirement applies. The requirement specifies which JWT providers should be used.

JwtProvider
~~~~~~~~~~~

:ref:`JwtProvider <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.JwtProvider>` specifies how a JWT should be verified. It has the following fields:

* ``issuer``: the principal that issued the JWT, usually a URL or an email address.
* ``audiences``: a list of JWT audiences allowed to access. A JWT containing any of these audiences will be accepted.
  If not specified, the audiences in JWT will not be checked.
* ``local_jwks``: fetch JWKS in local data source, either in a local file or embedded in the inline string.
* ``remote_jwks``: fetch JWKS from a remote HTTP server, also specify cache duration.
* ``forward``: if true, JWT will be forwarded to the upstream.
* ``from_headers``: extract JWT from HTTP headers.
* ``from_params``: extract JWT from query parameters.
* ``from_cookies``: extract JWT from HTTP request cookies.
* ``forward_payload_header``: forward the JWT payload in the specified HTTP header.
* ``claim_to_headers``: copy JWT claim to HTTP header.
* ``jwt_cache_config``: Enables JWT cache, its size can be specified by ``jwt_cache_size``. Only valid JWTs are cached.

Default Extract Location
~~~~~~~~~~~~~~~~~~~~~~~~

If :ref:`from_headers <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtProvider.from_headers>` and
:ref:`from_params <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtProvider.from_params>` is empty, the default location to extract JWT is from HTTP header::

  Authorization: Bearer <token>

The ``Bearer`` authentication scheme is case-insensitive, so ``bearer`` and ``BEARER`` are also accepted.
The token itself remains case-sensitive.
Set the runtime guard ``envoy.reloadable_features.jwt_authn_case_insensitive_bearer`` to ``false``
to restore case-sensitive matching, including for explicitly configured ``Bearer `` prefixes.

JWTs are also extracted from the query parameter key ``access_token`` as::

  /path?access_token=<JWT>

If a request has two tokens, one from the header and the other from the query parameter, all of them must be valid.

The :ref:`providers <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtAuthentication.providers>` field is a map, to map ``provider_name`` to a :ref:`JwtProvider <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.JwtProvider>`. The ``provider_name`` must be unique, it is referred by the fields :ref:`provider_name <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtRequirement.provider_name>` and :ref:`provider_name <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.ProviderWithAudiences.provider_name>`.

.. important::
   If :ref:`remote_jwks <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtProvider.remote_jwks>` is used, a ``jwks_cluster`` cluster is required to be specified in the field
   :ref:`cluster <envoy_v3_api_field_config.core.v3.HttpUri.cluster>`.

Due to above requirement, `OpenID Connect Discovery <https://openid.net/specs/openid-connect-discovery-1_0.html>`_ is not supported since the URL to fetch JWKS is in the response of the discovery. It is not easy to setup a cluster config for a dynamic URL.


Token Extraction from Custom HTTP Headers
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

If the JWT needs to be extracted in other HTTP header, use :ref:`from_headers <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtProvider.from_headers>` to specify the header name.
In addition to the :ref:`name <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtHeader.name>` field, which specifies the HTTP header name, the section can specify an optional :ref:`value_prefix <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtHeader.value_prefix>` value, as in:

.. yamlinclude:: _include/jwt-authn-headers-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.extensions.filters.http.jwt_authn]
       typed_config.providers.provider_name1.from_headers

The above will cause the jwt_authn filter to look for the JWT in the ``x-jwt-header`` header, following the tag ``jwt_value``.
Any non-JWT characters (i.e., anything other than alphanumerics, `_`, `-`, and `.`) will be skipped,
and all following, contiguous, JWT-legal chars will be taken as the JWT.

This means all of the following will return a JWT of ``eyJFbnZveSI6ICJyb2NrcyJ9.e30.c2lnbmVk``:

.. code-block:: yaml

    x-jwt-header: jwt_value=eyJFbnZveSI6ICJyb2NrcyJ9.e30.c2lnbmVk

    x-jwt-header: {"jwt_value": "eyJFbnZveSI6ICJyb2NrcyJ9.e30.c2lnbmVk"}

    x-jwt-header: beta:true,jwt_value:"eyJFbnZveSI6ICJyb2NrcyJ9.e30.c2lnbmVk",trace=1234


The header :ref:`name <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtHeader.name>` may be ``Authorization``.

The :ref:`value_prefix <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtHeader.value_prefix>` must match exactly, i.e., case-sensitively,
except for ``Bearer `` (including its trailing space) in the ``Authorization`` header, which matches case-insensitively.
If the :ref:`value_prefix <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtHeader.value_prefix>` is not found, the header is skipped, not considered as a source for a JWT.

If there are no JWT-legal characters after the :ref:`value_prefix <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtHeader.value_prefix>`, the entire string after it
is taken to be the JWT. This is unlikely to succeed; the error will reported by the JWT parser.


Remote JWKS config example
~~~~~~~~~~~~~~~~~~~~~~~~~~

.. yamlinclude:: _include/jwt-authn-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.extensions.filters.http.jwt_authn]
       typed_config.providers

Above example fetches JWKS from a remote server with URL https://example.com/jwks.json. The token will be extracted from the default extract locations. The token will not be forwarded to upstream. JWT payload will not be added to the request header.

Following cluster **example_jwks_cluster** is needed to fetch JWKS.

.. yamlinclude:: _include/jwt-authn-filter.yaml
    :path: static_resources.clusters

Inline JWKS config example
~~~~~~~~~~~~~~~~~~~~~~~~~~

Another config example using inline JWKS:

.. yamlinclude:: _include/jwt-authn-inline-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.extensions.filters.http.jwt_authn]
       typed_config.providers

Above example uses config inline string to specify JWKS. The JWT will be extracted from HTTP headers as:

.. code-block::

     jwt-assertion: <JWT>

JWT payload will be added to the request header as following format:

.. code-block::

    x-jwt-payload: base64url_encoded(jwt_payload_in_JSON)

RequirementRule
~~~~~~~~~~~~~~~

:ref:`RequirementRule <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.RequirementRule>` has two fields:

* Field ``match`` specifies how a request can be matched; e.g. by HTTP headers, or by query parameters, or by path prefixes.
* Field ``requires`` specifies the JWT requirement, e.g. which provider is required.

.. important::
   - **If a request matches multiple rules, the first matched rule will apply**.
   - If the matched rule has empty ``requires`` field, **JWT verification is not required**.
   - If a request doesn't match any rules, **JWT verification is not required**.

Single requirement config example
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. yamlinclude:: _include/jwt-authn-single-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.extensions.filters.http.jwt_authn]
       typed_config

Above config uses single requirement rule, each rule may have either an empty requirement or a single requirement with one provider name.

Group requirement config example
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

.. yamlinclude:: _include/jwt-authn-group-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.extensions.filters.http.jwt_authn]
       typed_config

Above config uses more complex *group* requirements:

* The first *rule* specifies ``requires_any``; if any of ``provider1`` or ``provider2`` requirement is satisfied, the request is OK to proceed.
* The second *rule* specifies ``requires_all``; only if both ``provider1`` and ``provider2`` requirements are satisfied, the request is OK to proceed.

Copy validated JWT claims to HTTP request headers example
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

If a JWT is valid, you can add some of its claims of type (string, integer, boolean) to a new HTTP header to pass to the upstream. You can specify claims and headers in
`claim_to_headers` field. Nested claims are also supported.

The field :ref:`claim_to_headers <envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtProvider.claim_to_headers>` is a repeat of message :ref:`JWTClaimToHeader <envoy_v3_api_msg_extensions.filters.http.jwt_authn.v3.JWTClaimToHeader>` which has these fields:

* Field ``header_name`` specifies the name of new http header reserved for jwt claim. If this header is already present with some other value then it will be replaced with the claim value. If the claim value doesn't exist then this header wouldn't be available for any other value. The filter strips every configured ``forward_payload_header`` and ``claim_to_headers`` header name from the request before applying rules, including on paths that bypass JWT verification (empty ``requires``, per-route ``disabled``, or CORS preflight bypass), so client-supplied values cannot be forwarded as authenticated identity.
* Field ``claim_name`` specifies the claim from the verified JWT, split on ``.`` to address nested
  claims: ``nested.claim.key`` resolves to ``key`` inside ``claim`` inside ``nested``.
* Field ``claim_path`` specifies the same thing as an explicit list of segments, for claims whose
  own names contain dots. Exactly one of ``claim_name`` and ``claim_path`` must be set.

.. yamlinclude:: _include/jwt-authn-claim-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.extensions.filters.http.jwt_authn]
       typed_config.providers.provider_name2.claim_to_headers

In this example the `tenants` claim is an object, therefore the JWT claim ("sub", "nested.claim.key" and "tenants") will be added to HTTP headers as following format:

.. code-block::

    x-jwt-claim-sub: <JWT Claim>
    x-jwt-claim-nested-key: <JWT Claim>
    x-jwt-tenants: <Base64 encoded JSON JWT Claim>

Claim names which contain dots
~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~

Because ``claim_name`` is always split on ``.``, a claim whose own name contains a dot is not
addressable through it. Use :ref:`claim_path
<envoy_v3_api_field_extensions.filters.http.jwt_authn.v3.JwtClaimToHeader.claim_path>` instead,
which takes the path one segment at a time and matches each segment in full. Given the payload:

.. code-block:: json

    {"a.b": {"c.d": "x.y.z"}}

the value ``x.y.z`` is copied to a header by:

.. yamlinclude:: _include/jwt-authn-claim-path-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.jwt_authn]
       typed_config.providers.dotted_claims.claim_to_headers

The single-segment case covers the URL-namespaced claims issued by many OIDC providers:

.. yamlinclude:: _include/jwt-authn-claim-path-filter.yaml
    :path:
       static_resources.listeners[name=listener_0]
       filter_chains[0]
       filters[name=envoy.filters.network.http_connection_manager]
       typed_config.http_filters[name=envoy.filters.http.jwt_authn]
       typed_config.providers.namespaced_claims.claim_to_headers

Statistics
----------

The JWT authentication filter outputs statistics in the ``http.<stat_prefix>.jwt_authn.`` namespace.
The :ref:`stat prefix <envoy_v3_api_field_extensions.filters.network.http_connection_manager.v3.HttpConnectionManager.stat_prefix>`
comes from the owning HTTP connection manager.

.. csv-table::
  :header: Name, Type, Description
  :widths: 1, 1, 2

  allowed, Counter, Total requests that passed JWT authentication
  denied, Counter, Total requests that failed JWT authentication
  cors_preflight_bypassed, Counter, Total CORS preflight requests that bypassed JWT authentication
  jwks_fetch_success, Counter, Total successful JWKS (JSON Web Key Set) remote fetches
  jwks_fetch_failed, Counter, Total failed JWKS remote fetch attempts
  jwt_cache_hit, Counter, Total JWT cache hits where a previously validated token was reused
  jwt_cache_miss, Counter, Total JWT cache misses requiring full token validation


.. _config_jwt_authn_extract_only_security:

Extract-Only Mode Security Considerations
------------------------------------------

.. warning::

   **SECURITY WARNING**: The ``extract_only_without_validation``
   requirement type does **NOT** verify JWT signatures. Any party can craft
   a JWT with arbitrary claims, and those claims will be extracted and
   forwarded as HTTP headers.

   **Verification status header (default on):**

   When this mode is active, Envoy sets a verification status header on
   requests whose JWT is present but fails signature verification:

   .. code-block:: yaml

      x-jwt-signature-verified: false

   The header is NOT set when the JWT is valid or when no JWT is present.
   This means the header's presence is a meaningful signal: if set, the
   JWT failed verification and downstream filters should not trust any
   JWT-derived claim headers.

   **RBAC integration:**

   If RBAC policies match on JWT-derived claim headers (e.g.,
   ``x-jwt-claim-role``), add a corresponding principal check for the
   verification status header. Example RBAC policy that only allows
   verified admin claims:

   .. yamlinclude:: _include/jwt-authn-extract-only-rbac.yaml
       :path:
          static_resources.listeners[name=listener_0]
          filter_chains[0]
          filters[name=envoy.filters.network.http_connection_manager]
          typed_config.http_filters[name=envoy.filters.http.rbac]

   **Configuration:**

   The header name is configurable via ``verification_status_header`` in
   ``ExtractOnlyWithoutValidation``. The header is set by default, but this behavior can be
   disabled via the ``envoy.reloadable_features.jwt_authn_add_verification_status_header``
   runtime flag.

   **Recommended alternative:** Use ``provider_name`` with ``remote_jwks``
   or ``local_jwks`` for full signature verification.

