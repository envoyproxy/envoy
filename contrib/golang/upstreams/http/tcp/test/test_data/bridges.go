package main

import (
	_ "example.com/test-data/add_data"
	_ "example.com/test-data/buffered"
	_ "example.com/test-data/header_op"
	_ "example.com/test-data/large_request"
	_ "example.com/test-data/local_reply"
	_ "example.com/test-data/panic"
	_ "example.com/test-data/property"
	_ "example.com/test-data/self_half_close"
	_ "example.com/test-data/streaming"
)

func main() {}
