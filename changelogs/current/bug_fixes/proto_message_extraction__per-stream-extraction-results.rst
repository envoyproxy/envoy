Fixed the proto message extraction filter sharing extraction results between streams. The
extractor of a gRPC method is shared by every stream on every worker thread, but it also stored the
extracted messages, so concurrent streams of the same method could put another stream's extracted
fields into their dynamic metadata, and streams on different worker threads raced on the stored
results, which could read freed memory. Each stream now keeps its own extraction results.
