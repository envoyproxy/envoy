Added the optional ``onConnectionAccepted`` and ``onRequestHeaders`` hooks to
``ExtensibleRuntime::Provider``. They let a provider set up connection-level state when a downstream
connection is accepted, and request-level state when the HTTP connection manager receives the
headers of a request. See :ref:`Extensible runtime <arch_overview_runtime_extensible_runtime>`.
