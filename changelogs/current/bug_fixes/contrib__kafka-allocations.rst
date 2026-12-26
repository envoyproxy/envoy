Fixed the Kafka broker and mesh filters allocating memory for the lengths of arrays, strings and
byte arrays before the data was received. A single small message could make Envoy allocate gigabytes
of memory or terminate. The Kafka mesh filter also no longer compares the rest of a record batch for
every record, which took quadratic time.
