Fixed the Rust SDK's synchronous feedback resource monitor reporting no pressure when
``SynchronousFeedbackResourceMonitor::resource_usage`` panics, which stopped every load shed point with a
trigger on the resource from shedding load. A panic now reports the pressure that the monitor last
returned, or 0 when it has not returned one yet.
