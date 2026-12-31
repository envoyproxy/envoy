package sdk

import (
	"fmt"

	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

// For built-in plugin factories in the host binary directly. DO NOT use this for independently
// compiled module or plugins.
var httpFilterConfigFactoryRegistry = make(map[string]shared.HttpFilterConfigFactory)
var listenerFilterConfigFactoryRegistry = make(map[string]shared.ListenerFilterConfigFactory)
var networkFilterConfigFactoryRegistry = make(map[string]shared.NetworkFilterConfigFactory)
var udpListenerFilterConfigFactoryRegistry = make(map[string]shared.UdpListenerFilterConfigFactory)
var statSinkConfigFactoryRegistry = make(map[string]shared.StatSinkConfigFactory)
var earlyHeaderMutationConfigFactoryRegistry = make(map[string]shared.EarlyHeaderMutationConfigFactory)
var headerFormatterConfigFactoryRegistry = make(map[string]shared.HeaderFormatterConfigFactory)
var bootstrapExtensionConfigFactoryRegistry = make(map[string]shared.BootstrapExtensionConfigFactory)
var tracerConfigFactoryRegistry = make(map[string]shared.TracerConfigFactory)

// NewBootstrapExtensionConfig creates a bootstrap configuration for the given name and config.
func NewBootstrapExtensionConfig(handle shared.BootstrapExtensionConfigHandle, name string,
	unparsedConfig []byte) (shared.BootstrapExtensionConfig, error) {
	factory := bootstrapExtensionConfigFactoryRegistry[name]
	if factory == nil {
		return nil, fmt.Errorf("failed to get bootstrap extension config factory for %s", name)
	}
	return factory.Create(handle, unparsedConfig)
}

// GetBootstrapExtensionConfigFactory gets the bootstrap configuration factory for name.
func GetBootstrapExtensionConfigFactory(name string) shared.BootstrapExtensionConfigFactory {
	return bootstrapExtensionConfigFactoryRegistry[name]
}

// RegisterBootstrapExtensionConfigFactories registers bootstrap configuration factories.
// This function MUST only be called from init() functions.
func RegisterBootstrapExtensionConfigFactories(factories map[string]shared.BootstrapExtensionConfigFactory) {
	for name, factory := range factories {
		if _, ok := bootstrapExtensionConfigFactoryRegistry[name]; ok {
			panic("bootstrap extension config factory already registered: " + name)
		}
		bootstrapExtensionConfigFactoryRegistry[name] = factory
	}
}

var clusterConfigFactoryRegistry = make(map[string]shared.ClusterConfigFactory)

// NewClusterConfig creates a configuration for the named cluster implementation.
func NewClusterConfig(handle shared.ClusterConfigHandle, name string,
	unparsedConfig []byte) (shared.ClusterConfig, error) {
	factory := clusterConfigFactoryRegistry[name]
	if factory == nil {
		return nil, fmt.Errorf("failed to get cluster config factory for %s", name)
	}
	return factory.Create(handle, unparsedConfig)
}

// GetClusterConfigFactory gets the cluster configuration factory for name.
func GetClusterConfigFactory(name string) shared.ClusterConfigFactory {
	return clusterConfigFactoryRegistry[name]
}

// RegisterClusterConfigFactories registers cluster configuration factories.
// This function MUST only be called from init() functions.
func RegisterClusterConfigFactories(factories map[string]shared.ClusterConfigFactory) {
	for name, factory := range factories {
		if _, ok := clusterConfigFactoryRegistry[name]; ok {
			panic("cluster config factory already registered: " + name)
		}
		clusterConfigFactoryRegistry[name] = factory
	}
}

// NewHttpFilterFactory creates a new plugin factory for the given plugin name and unparsed config.
func NewHttpFilterFactory(handle shared.HttpFilterConfigHandle, name string,
	unparsedConfig []byte) (shared.HttpFilterFactory, error) {
	configFactory := httpFilterConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get plugin config factory")
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetHttpFilterConfigFactory gets the plugin config factory for the given plugin name.
func GetHttpFilterConfigFactory(name string) shared.HttpFilterConfigFactory {
	return httpFilterConfigFactoryRegistry[name]
}

// RegisterHttpFilterConfigFactories registers plugin config factories for plugins in the composer
// binary itself. This function MUST only be called from init() functions.
func RegisterHttpFilterConfigFactories(factories map[string]shared.HttpFilterConfigFactory) {
	for name, factory := range factories {
		if _, ok := httpFilterConfigFactoryRegistry[name]; ok {
			// Same plugin name should only be register once in same lib.
			panic("plugin config factory already registered: " + name)
		}
		httpFilterConfigFactoryRegistry[name] = factory
	}
}

// NewListenerFilterFactory creates a new listener filter factory for the given plugin name and
// unparsed config.
func NewListenerFilterFactory(handle shared.ListenerFilterConfigHandle, name string,
	unparsedConfig []byte) (shared.ListenerFilterFactory, error) {
	configFactory := listenerFilterConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get listener filter config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetListenerFilterConfigFactory gets the listener filter config factory for the given plugin name.
func GetListenerFilterConfigFactory(name string) shared.ListenerFilterConfigFactory {
	return listenerFilterConfigFactoryRegistry[name]
}

// RegisterListenerFilterConfigFactories registers listener filter config factories for plugins in
// the composer binary itself. This function MUST only be called from init() functions.
func RegisterListenerFilterConfigFactories(factories map[string]shared.ListenerFilterConfigFactory) {
	for name, factory := range factories {
		if _, ok := listenerFilterConfigFactoryRegistry[name]; ok {
			panic("listener filter config factory already registered: " + name)
		}
		listenerFilterConfigFactoryRegistry[name] = factory
	}
}

// NewNetworkFilterFactory creates a new network filter factory for the given plugin name and
// unparsed config.
func NewNetworkFilterFactory(handle shared.NetworkFilterConfigHandle, name string,
	unparsedConfig []byte) (shared.NetworkFilterFactory, error) {
	configFactory := networkFilterConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get network filter config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetNetworkFilterConfigFactory gets the network filter config factory for the given plugin name.
func GetNetworkFilterConfigFactory(name string) shared.NetworkFilterConfigFactory {
	return networkFilterConfigFactoryRegistry[name]
}

// RegisterNetworkFilterConfigFactories registers network filter config factories for plugins in the
// composer binary itself. This function MUST only be called from init() functions.
func RegisterNetworkFilterConfigFactories(factories map[string]shared.NetworkFilterConfigFactory) {
	for name, factory := range factories {
		if _, ok := networkFilterConfigFactoryRegistry[name]; ok {
			panic("network filter config factory already registered: " + name)
		}
		networkFilterConfigFactoryRegistry[name] = factory
	}
}

// NewUdpListenerFilterFactory creates a new UDP listener filter factory for the given plugin name
// and unparsed config.
func NewUdpListenerFilterFactory(handle shared.UdpListenerFilterConfigHandle, name string,
	unparsedConfig []byte) (shared.UdpListenerFilterFactory, error) {
	configFactory := udpListenerFilterConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get UDP listener filter config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetUdpListenerFilterConfigFactory gets the UDP listener filter config factory for the given
// plugin name.
func GetUdpListenerFilterConfigFactory(name string) shared.UdpListenerFilterConfigFactory {
	return udpListenerFilterConfigFactoryRegistry[name]
}

// RegisterUdpListenerFilterConfigFactories registers UDP listener filter config factories for
// plugins in the composer binary itself. This function MUST only be called from init() functions.
func RegisterUdpListenerFilterConfigFactories(
	factories map[string]shared.UdpListenerFilterConfigFactory,
) {
	for name, factory := range factories {
		if _, ok := udpListenerFilterConfigFactoryRegistry[name]; ok {
			panic("UDP listener filter config factory already registered: " + name)
		}
		udpListenerFilterConfigFactoryRegistry[name] = factory
	}
}

// NewStatSink creates a new StatSink for the given sink name and unparsed config bytes.
func NewStatSink(handle shared.StatSinkHandle, name string,
	unparsedConfig []byte) (shared.StatSink, error) {
	configFactory := statSinkConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get stat sink config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetStatSinkConfigFactory gets the stat sink config factory for the given sink name.
func GetStatSinkConfigFactory(name string) shared.StatSinkConfigFactory {
	return statSinkConfigFactoryRegistry[name]
}

// RegisterStatSinkConfigFactories registers stat sink config factories for plugins in the
// composer binary itself. This function MUST only be called from init() functions.
func RegisterStatSinkConfigFactories(factories map[string]shared.StatSinkConfigFactory) {
	for name, factory := range factories {
		if _, ok := statSinkConfigFactoryRegistry[name]; ok {
			panic("stat sink config factory already registered: " + name)
		}
		statSinkConfigFactoryRegistry[name] = factory
	}
}

// NewEarlyHeaderMutation creates a new EarlyHeaderMutation for the given mutation name and
// unparsed config bytes.
func NewEarlyHeaderMutation(handle shared.EarlyHeaderMutationConfigHandle, name string,
	unparsedConfig []byte) (shared.EarlyHeaderMutation, error) {
	configFactory := earlyHeaderMutationConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get early header mutation config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// NewHeaderFormatterConfig creates a new HeaderFormatterConfig for the given formatter name and
// unparsed config bytes.
func NewHeaderFormatterConfig(handle shared.HeaderFormatterConfigHandle, name string,
	unparsedConfig shared.UnsafeEnvoyBuffer) (shared.HeaderFormatterConfig, error) {
	configFactory := headerFormatterConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get header formatter config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetHeaderFormatterConfigFactory gets the header formatter config factory for the given formatter
// name.
func GetHeaderFormatterConfigFactory(name string) shared.HeaderFormatterConfigFactory {
	return headerFormatterConfigFactoryRegistry[name]
}

// RegisterHeaderFormatterConfigFactories registers header formatter config factories for plugins in
// the composer binary itself. This function MUST only be called from init() functions.
func RegisterHeaderFormatterConfigFactories(
	factories map[string]shared.HeaderFormatterConfigFactory) {
	for name, factory := range factories {
		if _, ok := headerFormatterConfigFactoryRegistry[name]; ok {
			// Same plugin name should only be register once in same lib.
			panic("header formatter config factory already registered: " + name)
		}
		headerFormatterConfigFactoryRegistry[name] = factory
	}
}

// GetEarlyHeaderMutationConfigFactory gets the early header mutation config factory for the given
// mutation name.
func GetEarlyHeaderMutationConfigFactory(name string) shared.EarlyHeaderMutationConfigFactory {
	return earlyHeaderMutationConfigFactoryRegistry[name]
}

// RegisterEarlyHeaderMutationConfigFactories registers early header mutation config factories for
// plugins in the composer binary itself. This function MUST only be called from init() functions.
func RegisterEarlyHeaderMutationConfigFactories(
	factories map[string]shared.EarlyHeaderMutationConfigFactory) {
	for name, factory := range factories {
		if _, ok := earlyHeaderMutationConfigFactoryRegistry[name]; ok {
			panic("early header mutation config factory already registered: " + name)
		}
		earlyHeaderMutationConfigFactoryRegistry[name] = factory
	}
}

// NewTracerConfig creates a new TracerConfig for the given tracer name and unparsed config bytes.
func NewTracerConfig(handle shared.TracerConfigHandle, name string,
	unparsedConfig shared.UnsafeEnvoyBuffer) (shared.TracerConfig, error) {
	configFactory := tracerConfigFactoryRegistry[name]
	if configFactory == nil {
		return nil, fmt.Errorf("failed to get tracer config factory for %s", name)
	}
	return configFactory.Create(handle, unparsedConfig)
}

// GetTracerConfigFactory gets the tracer config factory for the given tracer name.
func GetTracerConfigFactory(name string) shared.TracerConfigFactory {
	return tracerConfigFactoryRegistry[name]
}

// RegisterTracerConfigFactories registers tracer config factories for plugins in the composer
// binary itself. This function MUST only be called from init() functions.
func RegisterTracerConfigFactories(factories map[string]shared.TracerConfigFactory) {
	for name, factory := range factories {
		if _, ok := tracerConfigFactoryRegistry[name]; ok {
			panic("tracer config factory already registered: " + name)
		}
		tracerConfigFactoryRegistry[name] = factory
	}
}
