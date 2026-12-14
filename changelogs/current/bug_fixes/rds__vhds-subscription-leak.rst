Fixed a leak of the VHDS subscription when an RDS update removes the ``vhds`` configuration from a route
configuration. The subscription was released without being destroyed, so it stayed subscribed.
