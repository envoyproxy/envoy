A dynamic module HTTP filter built with the Go SDK whose ``HttpFilterFactory.Create`` returns nil now
fails the request with a 500 and a warning log, as a module that fails to create its filter does and
as the Go SDK already closes the connection for a nil network filter, instead of passing every request
through. The change takes effect when a module is rebuilt against this SDK. A factory that wants a
stream to pass through returns ``&shared.EmptyHttpFilter{}``.
