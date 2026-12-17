Added ``Config::WorkerConfigUpdateNotifier``, which extensions can use to be notified on the main
thread, with the installed resource, once every worker uses a new version of an xDS resource.
Subscribers can also have the version that is already installed reported to them. Currently, RDS
route configurations for HTTP, Thrift, Dubbo, and generic proxy are notified.
