Fixed Compact protocol decoding rejecting partial map headers and long-form list/set headers with
a buffer underflow. The decoder now waits for the missing size bytes without consuming input or
changing output parameters.
