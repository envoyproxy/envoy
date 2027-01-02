Fixed the Mongo proxy decoder to reject message lengths smaller than the message header or larger than
48000000 bytes, the limit of MongoDB servers, before buffering the message, and to never read past
the end of a message while decoding it. As with other decoding errors, the filter stops decoding the
connection and continues to proxy it.
