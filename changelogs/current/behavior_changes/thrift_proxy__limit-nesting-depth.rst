Thrift protocol decoding now rejects messages with more than 64 open structs, lists, maps, or sets,
including the root struct. This bounds decoder state and recursive handling of protocol upgrade
objects and Twitter headers. Set runtime guard
``envoy.reloadable_features.thrift_decoder_nesting_limit`` to ``false`` to restore the previous
behavior.
