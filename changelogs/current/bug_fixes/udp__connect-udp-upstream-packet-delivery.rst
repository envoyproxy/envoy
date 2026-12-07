Hardened the ``CONNECT-UDP`` upstream to deliver received UDP packets downstream only after the
socket read loop has finished, and to stop delivering packets once the stream has been reset.
