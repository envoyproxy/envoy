Fixed crashes in the ``rocketmq_proxy`` network filter (contrib) when the custom header of a frame
was missing, did not contain a required field, or contained a field that is not a valid integer.
Such requests are now rejected with a system error response.
