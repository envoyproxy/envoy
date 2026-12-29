Fixed a bug where a filter that stopped the headers and later resumed iteration ended the stream
while an earlier filter still held the frame that ended it (``StopIterationNoBuffer``, body injected
later), so the body was dropped and the upstream received an empty body. Seen with ``ext_proc`` in
``STREAMED`` or ``FULL_DUPLEX_STREAMED`` body mode followed by ``ext_authz``. Such a filter now owns
the end of the stream until it resumes or injects it; if it never does, the stream stays open until
the stream idle timeout or the max stream duration. No effect with
``envoy.reloadable_features.filter_manager_per_filter_buffer`` enabled. This change can be
temporarily reverted by setting the runtime guard
``envoy.reloadable_features.filter_manager_continue_without_held_end_stream`` to ``false``.
