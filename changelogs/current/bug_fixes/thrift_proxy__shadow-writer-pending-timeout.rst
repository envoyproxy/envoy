Fixed a crash in the Thrift proxy shadow writer. When a shadow request was still
queued waiting for an upstream connection and the pending request timed out, the
queued protocol converter callbacks were flushed into a protocol converter that
had never been initialized, dereferencing an uninitialized protocol pointer and a
null buffer. The queued callbacks are now discarded and the shadow router is
cleaned up instead.
