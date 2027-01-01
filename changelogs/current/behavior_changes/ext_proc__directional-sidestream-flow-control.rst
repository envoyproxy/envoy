Side-stream watermark backpressure in ``ext_proc`` is now applied directionally: downstream
pushback is disabled once no further request external processing will occur (or downstream
``end_stream`` is received), and upstream pushback is only enabled while response external
processing is active (after response headers arrive and before upstream ``end_stream`` or
completion). This behavioral change can be reverted by setting the runtime guard
``envoy.reloadable_features.ext_proc_directional_sidestream_flow_control`` to ``false``.
