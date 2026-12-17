Hardened the ``CONNECT-UDP`` upstream to deliver the UDP packets received in a socket read event
downstream as a single batch of capsules after the read loop has finished, and to stop delivering
them once the stream has been reset.
