package abi

/*
#cgo darwin LDFLAGS: -Wl,-undefined,dynamic_lookup
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../../../abi/abi.h"

typedef const envoy_dynamic_module_type_envoy_buffer* ConstEnvoyBufferPtr;

extern void envoy_dynamic_module_go_sdk_filter_state_object_destroy(
    envoy_dynamic_module_type_filter_state_object_module_ptr module_object);

static inline envoy_dynamic_module_type_filter_state_object_module_ptr
handleToFilterStateObject(uintptr_t handle) {
  return (envoy_dynamic_module_type_filter_state_object_module_ptr)handle;
}
*/
import "C"
import (
	_ "embed"
	"fmt"
	"runtime"
	"runtime/cgo"
	"strconv"
	"sync"
	"unsafe"

	sdk "github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/buffer"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/internal/recovery"
	"github.com/envoyproxy/envoy/source/extensions/dynamic_modules/sdk/go/shared"
)

type httpFilterConfigWrapper struct {
	pluginFactory shared.HttpFilterFactory
	configHandle  *dymConfigHandle
}

type httpFilterConfigWrapperPerRoute struct {
	config any
}

type httpFilterWrapper = dymHttpFilterHandle

type httpFilterSharedDataWrapper struct {
	data any
}

const numManagerShards = 32

// The managers to keep track of configs and plugins.
type manager[T any] struct {
	data  [numManagerShards]map[uintptr]*T
	mutex [numManagerShards]sync.Mutex
}

func (m *manager[T]) record(item *T) unsafe.Pointer {
	pointer := unsafe.Pointer(item)
	index := uintptr(pointer) % numManagerShards
	m.mutex[index].Lock()
	defer m.mutex[index].Unlock()
	// Assume the map is initialized.
	m.data[index][uintptr(pointer)] = item
	return pointer
}

func (m *manager[T]) unwrap(itemPtr unsafe.Pointer) *T {
	return (*T)(itemPtr)
}

func (m *manager[T]) search(key uintptr) *T {
	index := key % numManagerShards
	m.mutex[index].Lock()
	defer m.mutex[index].Unlock()
	return m.data[index][key]
}

func (m *manager[T]) remove(itemPtr unsafe.Pointer) {
	index := uintptr(itemPtr) % numManagerShards
	m.mutex[index].Lock()
	defer m.mutex[index].Unlock()
	delete(m.data[index], uintptr(itemPtr))
}

func newManager[T any]() *manager[T] {
	m := &manager[T]{}
	for i := 0; i < numManagerShards; i++ {
		m.data[i] = make(map[uintptr]*T)
	}
	return m
}

var configManager = newManager[httpFilterConfigWrapper]()
var configPerRouteManager = newManager[httpFilterConfigWrapperPerRoute]()
var pluginManager = newManager[httpFilterWrapper]()
var sharedDataManager = newManager[httpFilterSharedDataWrapper]()

////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////

func nullModuleBuffer() C.envoy_dynamic_module_type_module_buffer {
	return C.envoy_dynamic_module_type_module_buffer{
		ptr:    nil,
		length: 0,
	}
}

func stringToModuleBuffer(str string) C.envoy_dynamic_module_type_module_buffer {
	return C.envoy_dynamic_module_type_module_buffer{
		ptr:    (*C.char)(unsafe.Pointer(unsafe.StringData(str))),
		length: C.size_t(len(str)),
	}
}

func bytesToModuleBuffer(b []byte) C.envoy_dynamic_module_type_module_buffer {
	return C.envoy_dynamic_module_type_module_buffer{
		ptr:    (*C.char)(unsafe.Pointer(unsafe.SliceData(b))),
		length: C.size_t(len(b)),
	}
}

func stringArrayToModuleBufferSlice(
	strs []string,
) []C.envoy_dynamic_module_type_module_buffer {
	views := make([]C.envoy_dynamic_module_type_module_buffer, len(strs))
	for i, str := range strs {
		views[i] = stringToModuleBuffer(str)
	}
	return views
}

func headersToModuleHttpHeaderSlice(
	headers [][2]string,
) []C.envoy_dynamic_module_type_module_http_header {
	views := make([]C.envoy_dynamic_module_type_module_http_header, len(headers))
	for i, header := range headers {
		views[i] = C.envoy_dynamic_module_type_module_http_header{
			key_ptr:      (*C.char)(unsafe.Pointer(unsafe.StringData(header[0]))),
			key_length:   C.size_t(len(header[0])),
			value_ptr:    (*C.char)(unsafe.Pointer(unsafe.StringData(header[1]))),
			value_length: C.size_t(len(header[1])),
		}
	}
	return views
}

func envoyBufferToStringUnsafe(buf C.envoy_dynamic_module_type_envoy_buffer) string {
	return unsafe.String((*byte)(unsafe.Pointer(buf.ptr)), buf.length)
}

func envoyBufferToBytesUnsafe(buf C.envoy_dynamic_module_type_envoy_buffer) []byte {
	return unsafe.Slice((*byte)(unsafe.Pointer(buf.ptr)), buf.length)
}

func envoyBufferToUnsafeEnvoyBuffer(buf C.envoy_dynamic_module_type_envoy_buffer) shared.UnsafeEnvoyBuffer {
	return shared.UnsafeEnvoyBuffer{
		Ptr: (*byte)(unsafe.Pointer(buf.ptr)),
		Len: uint64(buf.length),
	}
}

func envoyHttpHeaderSliceToUnsafeHeaderSlice(
	buf []C.envoy_dynamic_module_type_envoy_http_header,
) [][2]shared.UnsafeEnvoyBuffer {
	headers := make([][2]shared.UnsafeEnvoyBuffer, len(buf))
	for i, header := range buf {
		headers[i] = [2]shared.UnsafeEnvoyBuffer{
			{Ptr: (*byte)(unsafe.Pointer(header.key_ptr)), Len: uint64(header.key_length)},
			{Ptr: (*byte)(unsafe.Pointer(header.value_ptr)), Len: uint64(header.value_length)},
		}
	}
	return headers
}

func envoyBufferSliceToUnsafeEnvoyBufferSlice(
	buf []C.envoy_dynamic_module_type_envoy_buffer,
) []shared.UnsafeEnvoyBuffer {
	chunks := make([]shared.UnsafeEnvoyBuffer, 0, len(buf))
	for _, chunk := range buf {
		chunks = append(chunks, shared.UnsafeEnvoyBuffer{
			Ptr: (*byte)(unsafe.Pointer(chunk.ptr)),
			Len: uint64(chunk.length),
		})
	}
	return chunks
}

func hostLog(level shared.LogLevel, format string, args []any) {
	logLevel := uint32(level)
	// Quick check if logging is enabled at this level.
	if !bool(C.envoy_dynamic_module_callback_log_enabled(
		(C.envoy_dynamic_module_type_log_level)(logLevel),
	)) {
		return
	}
	message := fmt.Sprintf(format, args...)
	// Skip hostLog and the public Log wrapper so the host reports the module call site instead of a
	// location inside the SDK. An empty file is a fine fallback if the caller cannot be resolved.
	_, sourceFile, sourceLine, _ := runtime.Caller(2)
	C.envoy_dynamic_module_callback_log_v2(
		(C.envoy_dynamic_module_type_log_level)(logLevel),
		stringToModuleBuffer(message),
		stringToModuleBuffer(sourceFile),
		C.uint32_t(sourceLine),
	)
	runtime.KeepAlive(message)
	runtime.KeepAlive(sourceFile)
}

type dymHeaderMap struct {
	hostPluginPtr C.envoy_dynamic_module_type_http_filter_envoy_ptr
	headerType    C.envoy_dynamic_module_type_http_header_type
}

func (h *dymHeaderMap) getSingleHeader(key string, index uint64, valueCount *uint64) shared.UnsafeEnvoyBuffer {
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_get_header(
		h.hostPluginPtr,
		h.headerType,
		stringToModuleBuffer(key),
		&valueView,
		(C.size_t)(index),
		(*C.size_t)(valueCount),
	)

	if !bool(ret) || valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}
	}

	runtime.KeepAlive(key)
	return envoyBufferToUnsafeEnvoyBuffer(valueView)
}

func (h *dymHeaderMap) Get(key string) []shared.UnsafeEnvoyBuffer {
	valueCount := uint64(0)

	firstValue := h.getSingleHeader(key, 0, &valueCount)
	if valueCount == 0 {
		return []shared.UnsafeEnvoyBuffer{}
	}

	values := make([]shared.UnsafeEnvoyBuffer, 0, valueCount)
	values = append(values, firstValue)

	for i := uint64(1); i < valueCount; i++ {
		value := h.getSingleHeader(key, i, nil)
		values = append(values, value)
	}

	return values
}

func (h *dymHeaderMap) GetOne(key string) shared.UnsafeEnvoyBuffer {
	return h.getSingleHeader(key, 0, nil)
}

func (h *dymHeaderMap) GetAll() [][2]shared.UnsafeEnvoyBuffer {
	headerCount := C.envoy_dynamic_module_callback_http_get_headers_size(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_header_type)(h.headerType),
	)
	if headerCount == 0 {
		return nil
	}

	resultHeaders := make([]C.envoy_dynamic_module_type_envoy_http_header, headerCount)
	if !bool(C.envoy_dynamic_module_callback_http_get_headers(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_header_type)(h.headerType),
		unsafe.SliceData(resultHeaders),
	)) {
		return nil
	}
	finalResult := envoyHttpHeaderSliceToUnsafeHeaderSlice(resultHeaders)
	runtime.KeepAlive(resultHeaders)
	return finalResult
}

func (h *dymHeaderMap) Set(key, value string) {
	C.envoy_dynamic_module_callback_http_set_header(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_header_type)(h.headerType),
		stringToModuleBuffer(key),
		stringToModuleBuffer(value),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (h *dymHeaderMap) Add(key, value string) {
	C.envoy_dynamic_module_callback_http_add_header(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_header_type)(h.headerType),
		stringToModuleBuffer(key),
		stringToModuleBuffer(value),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (h *dymHeaderMap) Remove(key string) {
	// The ABI use the set to nil to remove the header.
	C.envoy_dynamic_module_callback_http_set_header(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_header_type)(h.headerType),
		stringToModuleBuffer(key),
		nullModuleBuffer(),
	)
	runtime.KeepAlive(key)
}

type dymBodyBuffer struct {
	hostPluginPtr C.envoy_dynamic_module_type_http_filter_envoy_ptr
	bufferType    C.envoy_dynamic_module_type_http_body_type
}

func (b *dymBodyBuffer) GetChunks() []shared.UnsafeEnvoyBuffer {
	var chunksSize C.size_t = 0
	size := C.envoy_dynamic_module_callback_http_get_body_chunks_size(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(b.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_body_type)(b.bufferType),
	)
	chunksSize = size
	if chunksSize == 0 {
		return nil
	}

	resultChunks := make([]C.envoy_dynamic_module_type_envoy_buffer, chunksSize)
	C.envoy_dynamic_module_callback_http_get_body_chunks(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(b.hostPluginPtr),
		(C.envoy_dynamic_module_type_http_body_type)(b.bufferType),
		unsafe.SliceData(resultChunks),
	)
	runtime.KeepAlive(resultChunks)
	return envoyBufferSliceToUnsafeEnvoyBufferSlice(resultChunks)
}

func (b *dymBodyBuffer) GetSize() uint64 {
	size := C.envoy_dynamic_module_callback_http_get_body_size(
		b.hostPluginPtr,
		b.bufferType,
	)
	return uint64(size)
}

func (b *dymBodyBuffer) Append(data []byte) {
	if len(data) == 0 {
		return
	}
	C.envoy_dynamic_module_callback_http_append_body(
		b.hostPluginPtr,
		b.bufferType,
		bytesToModuleBuffer(data),
	)
	runtime.KeepAlive(data)
}

func (b *dymBodyBuffer) Drain(size uint64) {
	C.envoy_dynamic_module_callback_http_drain_body(
		b.hostPluginPtr,
		b.bufferType,
		(C.size_t)(size),
	)
}

type dymScheduler struct {
	schedulerPtr  unsafe.Pointer
	schedulerLock sync.Mutex
	nextTaskID    uint64
	tasks         map[uint64]func()
	commitFunc    func(unsafe.Pointer, C.uint64_t)
}

func newDymScheduler(
	schedulerPtr unsafe.Pointer,
	commitFunc func(unsafe.Pointer, C.uint64_t),
) *dymScheduler {
	return &dymScheduler{
		schedulerPtr: schedulerPtr,
		tasks:        make(map[uint64]func()),
		commitFunc:   commitFunc,
	}
}

func (s *dymScheduler) Schedule(task func()) {
	// Lock the scheduler to prevent concurrent access
	s.schedulerLock.Lock()
	taskID := s.nextTaskID
	s.nextTaskID++
	s.tasks[taskID] = task
	s.schedulerLock.Unlock()

	// Call the host to schedule the task, passing the task ID as context
	s.commitFunc(s.schedulerPtr, C.uint64_t(taskID))
}

func (s *dymScheduler) onScheduled(taskID uint64) {
	s.schedulerLock.Lock()
	task := s.tasks[taskID]
	delete(s.tasks, taskID)
	s.schedulerLock.Unlock()
	if task != nil {
		task()
	}
}

type dymSpan struct {
	hostPluginPtr C.envoy_dynamic_module_type_http_filter_envoy_ptr
	spanPtr       C.envoy_dynamic_module_type_span_envoy_ptr
}

func (s *dymSpan) SetTag(key, value string) {
	if s == nil || s.spanPtr == nil {
		return
	}
	C.envoy_dynamic_module_callback_http_span_set_tag(
		s.spanPtr,
		stringToModuleBuffer(key),
		stringToModuleBuffer(value),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (s *dymSpan) SetTags(tags [][2]string) {
	if s == nil || s.spanPtr == nil || len(tags) == 0 {
		return
	}
	pairs := make([]C.envoy_dynamic_module_type_module_key_value_pair, len(tags))
	for i, tag := range tags {
		pairs[i] = C.envoy_dynamic_module_type_module_key_value_pair{
			key_ptr:      (*C.char)(unsafe.Pointer(unsafe.StringData(tag[0]))),
			key_length:   C.size_t(len(tag[0])),
			value_ptr:    (*C.char)(unsafe.Pointer(unsafe.StringData(tag[1]))),
			value_length: C.size_t(len(tag[1])),
		}
	}
	C.envoy_dynamic_module_callback_http_span_set_tag_batch(
		s.spanPtr,
		&pairs[0],
		C.size_t(len(pairs)),
	)
	runtime.KeepAlive(tags)
}

func (s *dymSpan) SetOperation(operation string) {
	if s == nil || s.spanPtr == nil {
		return
	}
	C.envoy_dynamic_module_callback_http_span_set_operation(
		s.spanPtr,
		stringToModuleBuffer(operation),
	)
	runtime.KeepAlive(operation)
}

func (s *dymSpan) Log(event string) {
	if s == nil || s.spanPtr == nil {
		return
	}
	C.envoy_dynamic_module_callback_http_span_log(
		s.hostPluginPtr,
		s.spanPtr,
		stringToModuleBuffer(event),
	)
	runtime.KeepAlive(event)
}

func (s *dymSpan) SetSampled(sampled bool) {
	if s == nil || s.spanPtr == nil {
		return
	}
	C.envoy_dynamic_module_callback_http_span_set_sampled(s.spanPtr, C.bool(sampled))
}

func (s *dymSpan) GetBaggage(key string) (shared.UnsafeEnvoyBuffer, bool) {
	if s == nil || s.spanPtr == nil {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_span_get_baggage(
		s.spanPtr,
		stringToModuleBuffer(key),
		&valueView,
	)
	runtime.KeepAlive(key)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (s *dymSpan) SetBaggage(key, value string) {
	if s == nil || s.spanPtr == nil {
		return
	}
	C.envoy_dynamic_module_callback_http_span_set_baggage(
		s.spanPtr,
		stringToModuleBuffer(key),
		stringToModuleBuffer(value),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (s *dymSpan) GetTraceID() (shared.UnsafeEnvoyBuffer, bool) {
	if s == nil || s.spanPtr == nil {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_span_get_trace_id(s.spanPtr, &valueView)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (s *dymSpan) GetSpanID() (shared.UnsafeEnvoyBuffer, bool) {
	if s == nil || s.spanPtr == nil {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_span_get_span_id(s.spanPtr, &valueView)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (s *dymSpan) IsSampled() bool {
	if s == nil || s.spanPtr == nil {
		return false
	}
	return bool(C.envoy_dynamic_module_callback_http_span_is_sampled(s.spanPtr))
}

func (s *dymSpan) SpawnChild(operation string) shared.ChildSpan {
	if s == nil || s.spanPtr == nil {
		return nil
	}
	childPtr := C.envoy_dynamic_module_callback_http_span_spawn_child(
		s.hostPluginPtr,
		s.spanPtr,
		stringToModuleBuffer(operation),
	)
	runtime.KeepAlive(operation)
	if childPtr == nil {
		return nil
	}
	return &dymChildSpan{
		dymSpan: dymSpan{
			hostPluginPtr: s.hostPluginPtr,
			spanPtr:       C.envoy_dynamic_module_type_span_envoy_ptr(childPtr),
		},
		childPtr: childPtr,
	}
}

type dymChildSpan struct {
	dymSpan
	childPtr C.envoy_dynamic_module_type_child_span_module_ptr
}

func (s *dymChildSpan) Finish() {
	if s == nil || s.childPtr == nil {
		return
	}
	C.envoy_dynamic_module_callback_http_child_span_finish(s.childPtr)
	s.childPtr = nil
	s.spanPtr = nil
}

type dymHttpFilterHandle struct {
	hostPluginPtr C.envoy_dynamic_module_type_http_filter_envoy_ptr

	requestHeaderMap     dymHeaderMap
	responseHeaderMap    dymHeaderMap
	requestTrailerMap    dymHeaderMap
	responseTrailerMap   dymHeaderMap
	receivedRequestBody  dymBodyBuffer
	receivedResponseBody dymBodyBuffer
	bufferedRequestBody  dymBodyBuffer
	bufferedResponseBody dymBodyBuffer

	plugin            shared.HttpFilter
	scheduler         *dymScheduler
	streamCompleted   bool
	streamDestoried   bool
	localResponseSent bool
	// failed is set once a request, response or asynchronous hook of the filter panicked. The filter
	// may be inconsistent after that, so only OnDestroy still calls it. Otherwise a later body hook
	// that returns Continue would release the headers that the hook that panicked had stopped.
	failed bool
	// deferredFailure is the failure that the event httpFailureEventID carries out.
	deferredFailure httpHookFailure
	// nextCalloutID was removed because callout ID is now returned by the host.

	calloutCallbacks map[uint64]shared.HttpCalloutCallback
	streamCallbacks  map[uint64]shared.HttpStreamCallback

	recordedSharedData []unsafe.Pointer
	// createSharedDataKeys holds the keys SetData wrote while Create ran, which a failed Create
	// blanks.
	createSharedDataKeys []string

	downstreamWatermarkCallbacks shared.DownstreamWatermarkCallbacks
}

func (h *dymHttpFilterHandle) GetMetadataString(source shared.MetadataSourceType, metadataNamespace, key string) (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer

	ret := C.envoy_dynamic_module_callback_http_get_metadata_string(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		&valueView,
	)
	if !bool(ret) || valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, false
	}

	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetMetadataNumber(source shared.MetadataSourceType, metadataNamespace, key string) (float64, bool) {
	var value C.double = 0

	ret := C.envoy_dynamic_module_callback_http_get_metadata_number(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		&value,
	)
	if !bool(ret) {
		return 0, false
	}

	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	return float64(value), true
}

func (h *dymHttpFilterHandle) GetMetadataBool(source shared.MetadataSourceType, metadataNamespace, key string) (bool, bool) {
	var value C.bool

	ret := C.envoy_dynamic_module_callback_http_get_metadata_bool(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		&value,
	)
	if !bool(ret) {
		return false, false
	}

	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	return bool(value), true
}

func (h *dymHttpFilterHandle) GetMetadataKeys(source shared.MetadataSourceType, metadataNamespace string) []shared.UnsafeEnvoyBuffer {
	count := C.envoy_dynamic_module_callback_http_get_metadata_keys_count(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
	)
	if count == 0 {
		runtime.KeepAlive(metadataNamespace)
		return nil
	}

	buffers := make([]C.envoy_dynamic_module_type_envoy_buffer, int(count))
	ret := C.envoy_dynamic_module_callback_http_get_metadata_keys(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		&buffers[0],
	)
	runtime.KeepAlive(metadataNamespace)
	if !bool(ret) {
		return nil
	}

	runtime.KeepAlive(buffers)
	return envoyBufferSliceToUnsafeEnvoyBufferSlice(buffers)
}

func (h *dymHttpFilterHandle) GetMetadataNamespaces(source shared.MetadataSourceType) []shared.UnsafeEnvoyBuffer {
	count := C.envoy_dynamic_module_callback_http_get_metadata_namespaces_count(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
	)
	if count == 0 {
		return nil
	}

	buffers := make([]C.envoy_dynamic_module_type_envoy_buffer, int(count))
	ret := C.envoy_dynamic_module_callback_http_get_metadata_namespaces(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		&buffers[0],
	)
	if !bool(ret) {
		return nil
	}

	runtime.KeepAlive(buffers)
	return envoyBufferSliceToUnsafeEnvoyBufferSlice(buffers)
}

func (h *dymHttpFilterHandle) AddMetadataListNumber(metadataNamespace, key string, value float64) bool {
	ret := C.envoy_dynamic_module_callback_http_add_dynamic_metadata_list_number(
		h.hostPluginPtr,
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		(C.double)(value),
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	return bool(ret)
}

func (h *dymHttpFilterHandle) AddMetadataListString(metadataNamespace, key string, value string) bool {
	ret := C.envoy_dynamic_module_callback_http_add_dynamic_metadata_list_string(
		h.hostPluginPtr,
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		stringToModuleBuffer(value),
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
	return bool(ret)
}

func (h *dymHttpFilterHandle) AddMetadataListBool(metadataNamespace, key string, value bool) bool {
	ret := C.envoy_dynamic_module_callback_http_add_dynamic_metadata_list_bool(
		h.hostPluginPtr,
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		(C.bool)(value),
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	return bool(ret)
}

func (h *dymHttpFilterHandle) GetMetadataListSize(source shared.MetadataSourceType, metadataNamespace, key string) (int, bool) {
	var result C.size_t = 0
	ret := C.envoy_dynamic_module_callback_http_get_metadata_list_size(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		&result,
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	if !bool(ret) {
		return 0, false
	}
	return int(result), true
}

func (h *dymHttpFilterHandle) GetMetadataListNumber(source shared.MetadataSourceType, metadataNamespace, key string, index int) (float64, bool) {
	var value C.double = 0
	ret := C.envoy_dynamic_module_callback_http_get_metadata_list_number(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		(C.size_t)(index),
		&value,
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	if !bool(ret) {
		return 0, false
	}
	return float64(value), true
}

func (h *dymHttpFilterHandle) GetMetadataListString(source shared.MetadataSourceType, metadataNamespace, key string, index int) (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_get_metadata_list_string(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		(C.size_t)(index),
		&valueView,
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	// Handle the case where the value is empty string.
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetMetadataListBool(source shared.MetadataSourceType, metadataNamespace, key string, index int) (bool, bool) {
	var value C.bool
	ret := C.envoy_dynamic_module_callback_http_get_metadata_list_bool(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		stringToModuleBuffer(key),
		(C.size_t)(index),
		&value,
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	if !bool(ret) {
		return false, false
	}
	return bool(value), true
}

func (h *dymHttpFilterHandle) SetMetadata(metadataNamespace, key string, value any) {
	var numValue float64 = 0
	var isNum bool = false
	var strValue string = ""
	var isStr bool = false

	switch v := value.(type) {
	case uint:
		numValue = float64(v)
		isNum = true
	case uint8:
		numValue = float64(v)
		isNum = true
	case uint16:
		numValue = float64(v)
		isNum = true
	case uint32:
		numValue = float64(v)
		isNum = true
	case uint64:
		numValue = float64(v)
		isNum = true
	case int:
		numValue = float64(v)
		isNum = true
	case int8:
		numValue = float64(v)
		isNum = true
	case int16:
		numValue = float64(v)
		isNum = true
	case int32:
		numValue = float64(v)
		isNum = true
	case int64:
		numValue = float64(v)
		isNum = true
	case float32:
		numValue = float64(v)
		isNum = true
	case float64:
		numValue = float64(v)
		isNum = true
	case bool:
		C.envoy_dynamic_module_callback_http_set_dynamic_metadata_bool(
			h.hostPluginPtr,
			stringToModuleBuffer(metadataNamespace),
			stringToModuleBuffer(key),
			(C.bool)(v),
		)
		runtime.KeepAlive(metadataNamespace)
		runtime.KeepAlive(key)
		return
	case string:
		strValue = v
		isStr = true
	}

	if isNum {
		C.envoy_dynamic_module_callback_http_set_dynamic_metadata_number(
			h.hostPluginPtr,
			stringToModuleBuffer(metadataNamespace),
			stringToModuleBuffer(key),
			(C.double)(numValue),
		)
	} else if isStr {
		C.envoy_dynamic_module_callback_http_set_dynamic_metadata_string(
			h.hostPluginPtr,
			stringToModuleBuffer(metadataNamespace),
			stringToModuleBuffer(key),
			stringToModuleBuffer(strValue),
		)
	}
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(key)
	runtime.KeepAlive(strValue)
}

func (h *dymHttpFilterHandle) SetMetadataStruct(metadataNamespace string, serializedStruct []byte) {
	C.envoy_dynamic_module_callback_http_set_dynamic_metadata_struct(
		h.hostPluginPtr,
		stringToModuleBuffer(metadataNamespace),
		bytesToModuleBuffer(serializedStruct),
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(serializedStruct)
}

func (h *dymHttpFilterHandle) SetTypedMetadata(metadataNamespace string, serializedAny []byte) {
	C.envoy_dynamic_module_callback_http_set_dynamic_typed_metadata(
		h.hostPluginPtr,
		stringToModuleBuffer(metadataNamespace),
		bytesToModuleBuffer(serializedAny),
	)
	runtime.KeepAlive(metadataNamespace)
	runtime.KeepAlive(serializedAny)
}

func (h *dymHttpFilterHandle) GetTypedMetadata(source shared.MetadataSourceType, metadataNamespace string) (shared.UnsafeEnvoyBuffer, shared.UnsafeEnvoyBuffer, bool) {
	var typeURLView C.envoy_dynamic_module_type_envoy_buffer
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	found := C.envoy_dynamic_module_callback_http_get_typed_metadata(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_metadata_source)(source),
		stringToModuleBuffer(metadataNamespace),
		&typeURLView,
		&valueView,
	)
	runtime.KeepAlive(metadataNamespace)
	if !bool(found) {
		return shared.UnsafeEnvoyBuffer{}, shared.UnsafeEnvoyBuffer{}, false
	}
	return envoyBufferToUnsafeEnvoyBuffer(typeURLView), envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetAttributeNumber(
	attributeID shared.AttributeID,
) (float64, bool) {
	var value C.uint64_t = 0

	ret := C.envoy_dynamic_module_callback_http_filter_get_attribute_int(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_attribute_id)(attributeID),
		&value,
	)
	if !bool(ret) {
		return 0, false
	}

	return float64(value), true
}

func (h *dymHttpFilterHandle) GetAttributeString(
	attributeID shared.AttributeID,
) (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer

	ret := C.envoy_dynamic_module_callback_http_filter_get_attribute_string(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_attribute_id)(attributeID),
		&valueView,
	)
	if !bool(ret) || valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, false
	}

	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetAttributeBool(
	attributeID shared.AttributeID,
) (bool, bool) {
	var value C.bool

	ret := C.envoy_dynamic_module_callback_http_filter_get_attribute_bool(
		h.hostPluginPtr,
		(C.envoy_dynamic_module_type_attribute_id)(attributeID),
		&value,
	)
	if !bool(ret) {
		return false, false
	}

	return bool(value), true
}

func (h *dymHttpFilterHandle) GetTimingInfo() shared.TimingInfo {
	var info C.envoy_dynamic_module_type_timing_info_v2
	C.envoy_dynamic_module_callback_http_get_timing_info(h.hostPluginPtr, &info)
	return shared.TimingInfo{
		StartTimeUnixNs:                       int64(info.start_time_unix_ns),
		DownstreamConnectionBeginNs:           int64(info.downstream_connection_begin_ns),
		DownstreamHandshakeStartNs:            int64(info.downstream_handshake_start_ns),
		DownstreamHandshakeCompleteNs:         int64(info.downstream_handshake_complete_ns),
		LastDownstreamHeaderRxByteReceivedNs:  int64(info.last_downstream_header_rx_byte_received_ns),
		LastDownstreamRxByteReceivedNs:        int64(info.last_downstream_rx_byte_received_ns),
		UpstreamConnectStartNs:                int64(info.upstream_connect_start_ns),
		UpstreamConnectCompleteNs:             int64(info.upstream_connect_complete_ns),
		UpstreamHandshakeCompleteNs:           int64(info.upstream_handshake_complete_ns),
		FirstUpstreamTxByteSentNs:             int64(info.first_upstream_tx_byte_sent_ns),
		LastUpstreamTxByteSentNs:              int64(info.last_upstream_tx_byte_sent_ns),
		FirstUpstreamRxByteReceivedNs:         int64(info.first_upstream_rx_byte_received_ns),
		FirstUpstreamRxBodyByteReceivedNs:     int64(info.first_upstream_rx_body_byte_received_ns),
		LastUpstreamRxByteReceivedNs:          int64(info.last_upstream_rx_byte_received_ns),
		FirstDownstreamTxByteSentNs:           int64(info.first_downstream_tx_byte_sent_ns),
		LastDownstreamTxByteSentNs:            int64(info.last_downstream_tx_byte_sent_ns),
		LastDownstreamAckReceivedNs:           int64(info.last_downstream_ack_received_ns),
		RequestCompleteDurationNs:             int64(info.request_complete_duration_ns),
		DownstreamConnectionEndNs:             int64(info.downstream_connection_end_ns),
		HasStartTime:                          bool(info.has_start_time),
		HasDownstreamConnectionBegin:          bool(info.has_downstream_connection_begin),
		HasDownstreamHandshakeStart:           bool(info.has_downstream_handshake_start),
		HasDownstreamHandshakeComplete:        bool(info.has_downstream_handshake_complete),
		HasLastDownstreamHeaderRxByteReceived: bool(info.has_last_downstream_header_rx_byte_received),
		HasLastDownstreamRxByteReceived:       bool(info.has_last_downstream_rx_byte_received),
		HasUpstreamConnectStart:               bool(info.has_upstream_connect_start),
		HasUpstreamConnectComplete:            bool(info.has_upstream_connect_complete),
		HasUpstreamHandshakeComplete:          bool(info.has_upstream_handshake_complete),
		HasFirstUpstreamTxByteSent:            bool(info.has_first_upstream_tx_byte_sent),
		HasLastUpstreamTxByteSent:             bool(info.has_last_upstream_tx_byte_sent),
		HasFirstUpstreamRxByteReceived:        bool(info.has_first_upstream_rx_byte_received),
		HasFirstUpstreamRxBodyByteReceived:    bool(info.has_first_upstream_rx_body_byte_received),
		HasLastUpstreamRxByteReceived:         bool(info.has_last_upstream_rx_byte_received),
		HasFirstDownstreamTxByteSent:          bool(info.has_first_downstream_tx_byte_sent),
		HasLastDownstreamTxByteSent:           bool(info.has_last_downstream_tx_byte_sent),
		HasLastDownstreamAckReceived:          bool(info.has_last_downstream_ack_received),
		HasRequestComplete:                    bool(info.has_request_complete),
		HasDownstreamConnectionEnd:            bool(info.has_downstream_connection_end),
	}
}

func (h *dymHttpFilterHandle) GetFilterStateTyped(key string) (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer

	ret := C.envoy_dynamic_module_callback_http_get_filter_state_typed(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
		&valueView,
	)
	runtime.KeepAlive(key)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetFilterStateFieldString(key, field string) (shared.UnsafeEnvoyBuffer, bool) {
	var result C.envoy_dynamic_module_type_envoy_buffer
	ok := C.envoy_dynamic_module_callback_http_get_filter_state_field_string(
		h.hostPluginPtr, stringToModuleBuffer(key), stringToModuleBuffer(field), &result,
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(field)
	if !bool(ok) || result.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, bool(ok)
	}
	return envoyBufferToUnsafeEnvoyBuffer(result), true
}

func (h *dymHttpFilterHandle) GetFilterStateFieldInt(key, field string) (int64, bool) {
	var result C.int64_t
	ok := C.envoy_dynamic_module_callback_http_get_filter_state_field_int(
		h.hostPluginPtr, stringToModuleBuffer(key), stringToModuleBuffer(field), &result,
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(field)
	return int64(result), bool(ok)
}

func (h *dymHttpFilterHandle) GetFilterState(key string) (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer

	ret := C.envoy_dynamic_module_callback_http_get_filter_state_bytes(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
		&valueView,
	)
	if !bool(ret) || valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, false
	}

	runtime.KeepAlive(key)
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) SetFilterState(key string, value []byte) {
	C.envoy_dynamic_module_callback_http_set_filter_state_bytes(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
		bytesToModuleBuffer(value),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
}

func (h *dymHttpFilterHandle) SetFilterStateValue(key string, value []byte, lifeSpan shared.FilterStateLifeSpan, streamSharing shared.FilterStateStreamSharing) bool {
	ret := C.envoy_dynamic_module_callback_http_set_filter_state_value(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
		bytesToModuleBuffer(value),
		C.envoy_dynamic_module_type_filter_state_life_span(lifeSpan),
		C.envoy_dynamic_module_type_filter_state_stream_sharing(streamSharing),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
	return bool(ret)
}

func (h *dymHttpFilterHandle) SetFilterStateTyped(key string, value []byte) bool {
	ret := C.envoy_dynamic_module_callback_http_set_filter_state_typed(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
		bytesToModuleBuffer(value),
	)
	runtime.KeepAlive(key)
	runtime.KeepAlive(value)
	return bool(ret)
}

func (h *dymHttpFilterHandle) HasFilterState(key string) bool {
	ret := C.envoy_dynamic_module_callback_http_has_filter_state(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
	)
	runtime.KeepAlive(key)
	return bool(ret)
}

func (h *dymHttpFilterHandle) SetFilterStateObject(key string, value any, lifeSpan shared.FilterStateLifeSpan) bool {
	handle := cgo.NewHandle(value)
	ret := C.envoy_dynamic_module_callback_http_set_filter_state_object(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
		C.handleToFilterStateObject(C.uintptr_t(handle)),
		C.envoy_dynamic_module_type_filter_state_object_destructor(
			C.envoy_dynamic_module_go_sdk_filter_state_object_destroy),
		C.envoy_dynamic_module_type_filter_state_life_span(lifeSpan),
	)
	runtime.KeepAlive(key)
	return bool(ret)
}

func (h *dymHttpFilterHandle) GetFilterStateObject(key string) (value any, found bool) {
	object := C.envoy_dynamic_module_callback_http_get_filter_state_object(
		h.hostPluginPtr,
		stringToModuleBuffer(key),
	)
	runtime.KeepAlive(key)
	if object == nil {
		return nil, false
	}
	// Value panics if another module stored the object.
	defer func() {
		if recover() != nil {
			value, found = nil, false
		}
	}()
	return cgo.Handle(uintptr(unsafe.Pointer(object))).Value(), true
}

func (h *dymHttpFilterHandle) GetData(key string) any {
	buf, found := h.GetMetadataString(shared.MetadataSourceTypeDynamic,
		"composer.shared_data", key)
	if !found {
		return nil
	}
	// Convert string back to uintptr safely.
	uintValue, err := strconv.ParseUint(buf.ToUnsafeString(), 10, 64)
	if err != nil {
		return nil
	}
	pointer := uintptr(uintValue)
	// Use search rather than unwrap because the go runtime will complain
	// the pointer parsed from string `pointer arithmetic result points to invalid allocation`.
	wrapper := sharedDataManager.search(pointer)
	if wrapper == nil {
		return nil
	}
	return wrapper.data
}

func (h *dymHttpFilterHandle) SetData(key string, value any) {
	wrapper := &httpFilterSharedDataWrapper{data: value}
	pointer := sharedDataManager.record(wrapper)
	h.recordedSharedData = append(h.recordedSharedData, pointer)
	if h.plugin == nil {
		// Create has not returned, so this key is blanked if it fails.
		h.createSharedDataKeys = append(h.createSharedDataKeys, key)
	}

	// Covert pointer to uintptr to string safely.
	stringValue := strconv.FormatUint(uint64(uintptr(pointer)), 10)
	h.SetMetadata("composer.shared_data", key, stringValue)
}

func (h *dymHttpFilterHandle) clearData() {
	for _, pointer := range h.recordedSharedData {
		sharedDataManager.remove(pointer)
	}
}

// releaseFailedCreateData releases what Create stored for a filter Envoy did not get, and blanks
// each key it set. The 500 still runs the response hooks of the stream's other filters, so a key
// left in the metadata would name the address of released data.
func (h *dymHttpFilterHandle) releaseFailedCreateData() {
	h.clearData()
	for _, key := range h.createSharedDataKeys {
		h.SetMetadata("composer.shared_data", key, "")
	}
}

func (h *dymHttpFilterHandle) SendLocalResponse(
	statusCode uint32,
	headers [][2]string,
	body []byte,
	detail string,
) {
	if h.failed {
		return
	}
	h.sendLocalResponse(statusCode, headers, body, detail)
}

// sendLocalResponse is SendLocalResponse without the check for a failed filter, for the reply that
// the SDK itself sends for one.
func (h *dymHttpFilterHandle) sendLocalResponse(
	statusCode uint32,
	headers [][2]string,
	body []byte,
	detail string,
) {
	h.localResponseSent = true

	// Prepare headers.
	headerViews := headersToModuleHttpHeaderSlice(headers)
	C.envoy_dynamic_module_callback_http_send_response(
		h.hostPluginPtr,
		(C.uint32_t)(statusCode),
		unsafe.SliceData(headerViews),
		(C.size_t)(len(headerViews)),
		bytesToModuleBuffer(body),
		stringToModuleBuffer(detail),
	)

	runtime.KeepAlive(body)
	runtime.KeepAlive(detail)
	runtime.KeepAlive(headers)
}

func (h *dymHttpFilterHandle) SendResponseHeaders(
	headers [][2]string, endOfStream bool,
) {
	if h.failed {
		return
	}
	// Prepare headers.
	headerViews := headersToModuleHttpHeaderSlice(headers)
	C.envoy_dynamic_module_callback_http_send_response_headers(
		h.hostPluginPtr,
		unsafe.SliceData(headerViews),
		(C.size_t)(len(headerViews)),
		(C.bool)(endOfStream),
	)
	runtime.KeepAlive(headers)
	runtime.KeepAlive(headerViews)
}

func (h *dymHttpFilterHandle) SendResponseData(
	data []byte, endOfStream bool,
) {
	if h.failed {
		return
	}
	C.envoy_dynamic_module_callback_http_send_response_data(
		h.hostPluginPtr,
		bytesToModuleBuffer(data),
		(C.bool)(endOfStream),
	)
	runtime.KeepAlive(data)
}

func (h *dymHttpFilterHandle) SendResponseTrailers(
	trailers [][2]string,
) {
	if h.failed {
		return
	}
	// Prepare trailers.
	trailerViews := headersToModuleHttpHeaderSlice(trailers)
	C.envoy_dynamic_module_callback_http_send_response_trailers(
		h.hostPluginPtr,
		unsafe.SliceData(trailerViews),
		(C.size_t)(len(trailerViews)),
	)
	runtime.KeepAlive(trailers)
	runtime.KeepAlive(trailerViews)
}

func (h *dymHttpFilterHandle) AddCustomFlag(flag string) {
	C.envoy_dynamic_module_callback_http_add_custom_flag(
		h.hostPluginPtr,
		stringToModuleBuffer(flag),
	)
}

func (h *dymHttpFilterHandle) ContinueRequest() {
	if h.failed {
		return
	}
	C.envoy_dynamic_module_callback_http_filter_continue_decoding(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
	)
}

func (h *dymHttpFilterHandle) ContinueResponse() {
	if h.failed {
		return
	}
	C.envoy_dynamic_module_callback_http_filter_continue_encoding(
		(C.envoy_dynamic_module_type_http_filter_envoy_ptr)(h.hostPluginPtr),
	)
}

func (h *dymHttpFilterHandle) ClearRouteCache() {
	C.envoy_dynamic_module_callback_http_clear_route_cache(h.hostPluginPtr)
}

func (h *dymHttpFilterHandle) RefreshRouteCluster() {
	C.envoy_dynamic_module_callback_http_clear_route_cluster_cache(h.hostPluginPtr)
}

func (h *dymHttpFilterHandle) GetWorkerIndex() uint32 {
	return uint32(C.envoy_dynamic_module_callback_http_filter_get_worker_index(h.hostPluginPtr))
}

func (h *dymHttpFilterHandle) SetSocketOptionInt(
	level, name int64,
	state shared.SocketOptionState,
	direction shared.SocketDirection,
	value int64,
) bool {
	ret := C.envoy_dynamic_module_callback_http_set_socket_option_int(
		h.hostPluginPtr,
		C.int64_t(level),
		C.int64_t(name),
		C.envoy_dynamic_module_type_socket_option_state(state),
		C.envoy_dynamic_module_type_socket_direction(direction),
		C.int64_t(value),
	)
	return bool(ret)
}

func (h *dymHttpFilterHandle) SetSocketOptionBytes(
	level, name int64,
	state shared.SocketOptionState,
	direction shared.SocketDirection,
	value []byte,
) bool {
	ret := C.envoy_dynamic_module_callback_http_set_socket_option_bytes(
		h.hostPluginPtr,
		C.int64_t(level),
		C.int64_t(name),
		C.envoy_dynamic_module_type_socket_option_state(state),
		C.envoy_dynamic_module_type_socket_direction(direction),
		bytesToModuleBuffer(value),
	)
	runtime.KeepAlive(value)
	return bool(ret)
}

func (h *dymHttpFilterHandle) GetSocketOptionInt(
	level, name int64,
	state shared.SocketOptionState,
	direction shared.SocketDirection,
) (int64, bool) {
	var value C.int64_t
	ret := C.envoy_dynamic_module_callback_http_get_socket_option_int(
		h.hostPluginPtr,
		C.int64_t(level),
		C.int64_t(name),
		C.envoy_dynamic_module_type_socket_option_state(state),
		C.envoy_dynamic_module_type_socket_direction(direction),
		&value,
	)
	if !bool(ret) {
		return 0, false
	}
	return int64(value), true
}

func (h *dymHttpFilterHandle) GetSocketOptionBytes(
	level, name int64,
	state shared.SocketOptionState,
	direction shared.SocketDirection,
) (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_get_socket_option_bytes(
		h.hostPluginPtr,
		C.int64_t(level),
		C.int64_t(name),
		C.envoy_dynamic_module_type_socket_option_state(state),
		C.envoy_dynamic_module_type_socket_direction(direction),
		&valueView,
	)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetBufferLimit() uint64 {
	return uint64(C.envoy_dynamic_module_callback_http_get_buffer_limit(h.hostPluginPtr))
}

func (h *dymHttpFilterHandle) SetBufferLimit(limit uint64) {
	C.envoy_dynamic_module_callback_http_set_buffer_limit(h.hostPluginPtr, C.uint64_t(limit))
}

func (h *dymHttpFilterHandle) GetActiveSpan() shared.Span {
	spanPtr := C.envoy_dynamic_module_callback_http_get_active_span(h.hostPluginPtr)
	if spanPtr == nil {
		return nil
	}
	return &dymSpan{
		hostPluginPtr: h.hostPluginPtr,
		spanPtr:       spanPtr,
	}
}

func (h *dymHttpFilterHandle) GetClusterName() (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_get_cluster_name(h.hostPluginPtr, &valueView)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetClusterHostCounts(priority uint32) (shared.ClusterHostCounts, bool) {
	var total C.size_t
	var healthy C.size_t
	var degraded C.size_t
	ret := C.envoy_dynamic_module_callback_http_get_cluster_host_count(
		h.hostPluginPtr,
		C.uint32_t(priority),
		&total,
		&healthy,
		&degraded,
	)
	if !bool(ret) {
		return shared.ClusterHostCounts{}, false
	}
	return shared.ClusterHostCounts{
		Total:    uint64(total),
		Healthy:  uint64(healthy),
		Degraded: uint64(degraded),
	}, true
}

func (h *dymHttpFilterHandle) GetUpstreamRemoteAddress() (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_get_upstream_remote_address(
		h.hostPluginPtr,
		&valueView,
	)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetDownstreamDirectRemoteAddress() (shared.UnsafeEnvoyBuffer, bool) {
	var valueView C.envoy_dynamic_module_type_envoy_buffer
	ret := C.envoy_dynamic_module_callback_http_get_downstream_direct_remote_address(
		h.hostPluginPtr,
		&valueView,
	)
	if !bool(ret) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	if valueView.ptr == nil || valueView.length == 0 {
		return shared.UnsafeEnvoyBuffer{}, true
	}
	return envoyBufferToUnsafeEnvoyBuffer(valueView), true
}

func (h *dymHttpFilterHandle) GetUpstreamHostsAttempted() []shared.UnsafeEnvoyBuffer {
	size := C.envoy_dynamic_module_callback_http_get_upstream_hosts_attempted_size(h.hostPluginPtr)
	if size == 0 {
		return nil
	}
	buffers := make([]C.envoy_dynamic_module_type_envoy_buffer, size)
	ret := C.envoy_dynamic_module_callback_http_get_upstream_hosts_attempted(
		h.hostPluginPtr,
		unsafe.SliceData(buffers),
	)
	if !bool(ret) {
		return nil
	}
	hosts := envoyBufferSliceToUnsafeEnvoyBufferSlice(buffers)
	runtime.KeepAlive(buffers)
	return hosts
}

func (h *dymHttpFilterHandle) GetUpstreamConnectionIDsAttempted() []uint64 {
	size := C.envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted_size(
		h.hostPluginPtr,
	)
	if size == 0 {
		return nil
	}
	connectionIDs := make([]uint64, size)
	ret := C.envoy_dynamic_module_callback_http_get_upstream_connection_ids_attempted(
		h.hostPluginPtr,
		(*C.uint64_t)(unsafe.Pointer(unsafe.SliceData(connectionIDs))),
	)
	runtime.KeepAlive(connectionIDs)
	if !bool(ret) {
		return nil
	}
	return connectionIDs
}

func (h *dymHttpFilterHandle) SetUpstreamOverrideHost(host string, strict bool) bool {
	ret := C.envoy_dynamic_module_callback_http_set_upstream_override_host(
		h.hostPluginPtr,
		stringToModuleBuffer(host),
		C.bool(strict),
	)
	runtime.KeepAlive(host)
	return bool(ret)
}

func (h *dymHttpFilterHandle) ResetStream(reason shared.HttpFilterStreamResetReason, details string) {
	C.envoy_dynamic_module_callback_http_filter_reset_stream(
		h.hostPluginPtr,
		C.envoy_dynamic_module_type_http_filter_stream_reset_reason(reason),
		stringToModuleBuffer(details),
	)
	runtime.KeepAlive(details)
}

func (h *dymHttpFilterHandle) SendGoAwayAndClose(graceful bool) {
	C.envoy_dynamic_module_callback_http_filter_send_go_away_and_close(
		h.hostPluginPtr,
		C.bool(graceful),
	)
}

func (h *dymHttpFilterHandle) DrainConnectionUponCompletion() {
	C.envoy_dynamic_module_callback_http_drain_connection_upon_completion(h.hostPluginPtr)
}

func (h *dymHttpFilterHandle) RecreateStream(headers [][2]string) bool {
	// A recreated stream would drop the failure that waits for a scheduled event.
	if h.failed {
		return false
	}
	headerViews := headersToModuleHttpHeaderSlice(headers)
	ret := C.envoy_dynamic_module_callback_http_filter_recreate_stream(
		h.hostPluginPtr,
		unsafe.SliceData(headerViews),
		C.size_t(len(headerViews)),
	)
	runtime.KeepAlive(headers)
	runtime.KeepAlive(headerViews)
	return bool(ret)
}

func (h *dymHttpFilterHandle) RequestHeaders() shared.HeaderMap {
	return &h.requestHeaderMap
}

func (h *dymHttpFilterHandle) BufferedRequestBody() shared.BodyBuffer {
	return &h.bufferedRequestBody
}

func (h *dymHttpFilterHandle) ReceivedRequestBody() shared.BodyBuffer {
	return &h.receivedRequestBody
}

func (h *dymHttpFilterHandle) RequestTrailers() shared.HeaderMap {
	return &h.requestTrailerMap
}

func (h *dymHttpFilterHandle) ResponseHeaders() shared.HeaderMap {
	return &h.responseHeaderMap
}

func (h *dymHttpFilterHandle) BufferedResponseBody() shared.BodyBuffer {
	return &h.bufferedResponseBody
}

func (h *dymHttpFilterHandle) ReceivedResponseBody() shared.BodyBuffer {
	return &h.receivedResponseBody
}

func (h *dymHttpFilterHandle) ReceivedBufferedRequestBody() bool {
	return bool(C.envoy_dynamic_module_callback_http_received_buffered_request_body(
		h.hostPluginPtr,
	))
}

func (h *dymHttpFilterHandle) ReceivedBufferedResponseBody() bool {
	return bool(C.envoy_dynamic_module_callback_http_received_buffered_response_body(
		h.hostPluginPtr,
	))
}

func (h *dymHttpFilterHandle) ResponseTrailers() shared.HeaderMap {
	return &h.responseTrailerMap
}

func (h *dymHttpFilterHandle) GetMostSpecificConfig() any {
	perRoutePtr := C.envoy_dynamic_module_callback_get_most_specific_route_config(
		h.hostPluginPtr,
	)
	if perRoutePtr != nil {
		w := configPerRouteManager.unwrap(unsafe.Pointer(perRoutePtr))
		return w.config
	}
	return nil
}

func (h *dymHttpFilterHandle) GetScheduler() shared.Scheduler {
	if h.scheduler == nil {
		// The scheduler is created lazily and should never be nil
		// in practice. But it will be nil in mock tests.
		schedulerPtr := C.envoy_dynamic_module_callback_http_filter_scheduler_new(
			h.hostPluginPtr)
		h.scheduler = newDymScheduler(
			unsafe.Pointer(schedulerPtr),
			func(schedulerPtr unsafe.Pointer, taskID C.uint64_t) {
				C.envoy_dynamic_module_callback_http_filter_scheduler_commit(
					(C.envoy_dynamic_module_type_http_filter_scheduler_module_ptr)(schedulerPtr),
					taskID,
				)
			},
		)

		runtime.SetFinalizer(h.scheduler, func(s *dymScheduler) {
			C.envoy_dynamic_module_callback_http_filter_scheduler_delete(
				(C.envoy_dynamic_module_type_http_filter_scheduler_module_ptr)(s.schedulerPtr),
			)
		})
	}
	return h.scheduler
}

func (h *dymHttpFilterHandle) Log(level shared.LogLevel, format string, args ...any) {
	hostLog(level, format, args)
}

func (h *dymHttpFilterHandle) GetLogLevel() shared.LogLevel {
	return shared.LogLevel(C.envoy_dynamic_module_callback_get_log_level())
}

func (h *dymHttpFilterHandle) IsLogLevelEnabled(level shared.LogLevel) bool {
	return bool(C.envoy_dynamic_module_callback_log_enabled(
		(C.envoy_dynamic_module_type_log_level)(uint32(level)),
	))
}

func (h *dymHttpFilterHandle) HttpCallout(
	cluster string, headers [][2]string, body []byte, timeoutMs uint64,
	cb shared.HttpCalloutCallback) (shared.HttpCalloutInitResult, uint64) {
	// Prepare headers.
	headerViews := headersToModuleHttpHeaderSlice(headers)
	var calloutID C.uint64_t = 0

	result := C.envoy_dynamic_module_callback_http_filter_http_callout(
		h.hostPluginPtr,
		&calloutID,
		stringToModuleBuffer(cluster),
		unsafe.SliceData(headerViews),
		(C.size_t)(len(headerViews)),
		bytesToModuleBuffer(body),
		(C.uint64_t)(timeoutMs),
	)

	runtime.KeepAlive(cluster)
	runtime.KeepAlive(headers)
	runtime.KeepAlive(body)
	runtime.KeepAlive(headerViews)

	goResult := shared.HttpCalloutInitResult(result)
	if goResult != shared.HttpCalloutInitSuccess {
		return goResult, 0
	}

	if h.calloutCallbacks == nil {
		h.calloutCallbacks = make(map[uint64]shared.HttpCalloutCallback)
	}
	h.calloutCallbacks[uint64(calloutID)] = cb

	return goResult, uint64(calloutID)
}

func (h *dymHttpFilterHandle) StartHttpStream(
	cluster string, headers [][2]string, body []byte, endOfStream bool, timeoutMs uint64,
	cb shared.HttpStreamCallback) (shared.HttpCalloutInitResult, uint64) {
	// Prepare headers.
	headerViews := headersToModuleHttpHeaderSlice(headers)
	var streamID C.uint64_t = 0

	result := C.envoy_dynamic_module_callback_http_filter_start_http_stream(
		h.hostPluginPtr,
		&streamID,
		stringToModuleBuffer(cluster),
		unsafe.SliceData(headerViews),
		(C.size_t)(len(headerViews)),
		bytesToModuleBuffer(body),
		(C.bool)(endOfStream),
		(C.uint64_t)(timeoutMs),
	)

	runtime.KeepAlive(cluster)
	runtime.KeepAlive(headers)
	runtime.KeepAlive(body)
	runtime.KeepAlive(headerViews)

	goResult := shared.HttpCalloutInitResult(result)
	if goResult != shared.HttpCalloutInitSuccess {
		return goResult, 0
	}

	if h.streamCallbacks == nil {
		h.streamCallbacks = make(map[uint64]shared.HttpStreamCallback)
	}
	h.streamCallbacks[uint64(streamID)] = cb

	return goResult, uint64(streamID)
}

func (h *dymHttpFilterHandle) SendHttpStreamData(
	streamID uint64, data []byte, endOfStream bool,
) bool {
	ret := C.envoy_dynamic_module_callback_http_stream_send_data(
		h.hostPluginPtr,
		(C.uint64_t)(streamID),
		bytesToModuleBuffer(data),
		(C.bool)(endOfStream),
	)
	runtime.KeepAlive(data)
	return bool(ret)
}

func (h *dymHttpFilterHandle) SendHttpStreamTrailers(
	streamID uint64, trailers [][2]string,
) bool {
	// Prepare trailers.
	trailerViews := headersToModuleHttpHeaderSlice(trailers)
	ret := C.envoy_dynamic_module_callback_http_stream_send_trailers(
		h.hostPluginPtr,
		(C.uint64_t)(streamID),
		unsafe.SliceData(trailerViews),
		(C.size_t)(len(trailerViews)),
	)
	runtime.KeepAlive(trailers)
	runtime.KeepAlive(trailerViews)
	return bool(ret)
}

func (h *dymHttpFilterHandle) ResetHttpStream(
	streamID uint64,
) {
	C.envoy_dynamic_module_callback_http_filter_reset_http_stream(
		h.hostPluginPtr,
		(C.uint64_t)(streamID),
	)
}

func (h *dymHttpFilterHandle) SetDownstreamWatermarkCallbacks(
	cbs shared.DownstreamWatermarkCallbacks,
) {
	h.downstreamWatermarkCallbacks = cbs
}

func (h *dymHttpFilterHandle) ClearDownstreamWatermarkCallbacks() {
	h.downstreamWatermarkCallbacks = nil
}

func (h *dymHttpFilterHandle) RecordHistogramValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	idUint64 := uint64(id)
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)

	ret := C.envoy_dynamic_module_callback_http_filter_record_histogram_value(
		h.hostPluginPtr,
		(C.size_t)(idUint64),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)

	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymHttpFilterHandle) SetGaugeValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	idUint64 := uint64(id)
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)

	ret := C.envoy_dynamic_module_callback_http_filter_set_gauge(
		h.hostPluginPtr,
		(C.size_t)(idUint64),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)

	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymHttpFilterHandle) IncrementGaugeValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_increment_gauge(
		h.hostPluginPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymHttpFilterHandle) DecrementGaugeValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_decrement_gauge(
		h.hostPluginPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymHttpFilterHandle) IncrementCounterValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_increment_counter(
		h.hostPluginPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymHttpFilterHandle) GetGenericSecret(
	id shared.GenericSecretID,
) (shared.UnsafeEnvoyBuffer, bool) {
	var value C.envoy_dynamic_module_type_envoy_buffer
	ok := C.envoy_dynamic_module_callback_http_filter_get_generic_secret(
		h.hostPluginPtr,
		(C.size_t)(uint64(id)),
		&value,
	)
	if !bool(ok) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	return envoyBufferToUnsafeEnvoyBuffer(value), true
}

func newDymStreamPluginHandle(
	hostPluginPtr C.envoy_dynamic_module_type_http_filter_envoy_ptr,
) *dymHttpFilterHandle {
	pluginHandle := &dymHttpFilterHandle{
		hostPluginPtr: hostPluginPtr,
		requestHeaderMap: dymHeaderMap{
			hostPluginPtr: hostPluginPtr,
			headerType:    C.envoy_dynamic_module_type_http_header_type(0),
		},
		requestTrailerMap: dymHeaderMap{
			hostPluginPtr: hostPluginPtr,
			headerType:    C.envoy_dynamic_module_type_http_header_type(1),
		},
		responseHeaderMap: dymHeaderMap{
			hostPluginPtr: hostPluginPtr,
			headerType:    C.envoy_dynamic_module_type_http_header_type(2),
		},
		responseTrailerMap: dymHeaderMap{
			hostPluginPtr: hostPluginPtr,
			headerType:    C.envoy_dynamic_module_type_http_header_type(3),
		},
		receivedRequestBody: dymBodyBuffer{
			hostPluginPtr: hostPluginPtr,
			bufferType:    C.envoy_dynamic_module_type_http_body_type(0),
		},
		bufferedRequestBody: dymBodyBuffer{
			hostPluginPtr: hostPluginPtr,
			bufferType:    C.envoy_dynamic_module_type_http_body_type(1),
		},
		receivedResponseBody: dymBodyBuffer{
			hostPluginPtr: hostPluginPtr,
			bufferType:    C.envoy_dynamic_module_type_http_body_type(2),
		},
		bufferedResponseBody: dymBodyBuffer{
			hostPluginPtr: hostPluginPtr,
			bufferType:    C.envoy_dynamic_module_type_http_body_type(3),
		},
	}
	return pluginHandle
}

type dymConfigHandle struct {
	dymCommonHandle

	hostConfigPtr    C.envoy_dynamic_module_type_http_filter_config_envoy_ptr
	calloutCallbacks map[uint64]shared.HttpCalloutCallback
	streamCallbacks  map[uint64]shared.HttpStreamCallback
	scheduler        *dymScheduler
}

func (h *dymConfigHandle) Log(level shared.LogLevel, format string, args ...any) {
	hostLog(level, format, args)
}

func (h *dymConfigHandle) GetLogLevel() shared.LogLevel {
	return shared.LogLevel(C.envoy_dynamic_module_callback_get_log_level())
}

func (h *dymConfigHandle) IsLogLevelEnabled(level shared.LogLevel) bool {
	return bool(C.envoy_dynamic_module_callback_log_enabled(
		(C.envoy_dynamic_module_type_log_level)(uint32(level)),
	))
}

func (h *dymConfigHandle) DefineHistogram(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	// Prepare tag keys.
	tagKeyViews := stringArrayToModuleBufferSlice(tagKeys)

	var metricID C.size_t = 0

	var tagKeyPtr *C.envoy_dynamic_module_type_module_buffer = nil
	if len(tagKeyViews) > 0 {
		tagKeyPtr = unsafe.SliceData(tagKeyViews)
	}

	result := C.envoy_dynamic_module_callback_http_filter_config_define_histogram(
		h.hostConfigPtr,
		stringToModuleBuffer(name),
		tagKeyPtr,
		(C.size_t)(len(tagKeyViews)),
		&metricID,
	)

	runtime.KeepAlive(name)
	runtime.KeepAlive(tagKeys)
	runtime.KeepAlive(tagKeyViews)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymConfigHandle) DefineGauge(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	// Prepare tag keys.
	tagKeyViews := stringArrayToModuleBufferSlice(tagKeys)

	var metricID C.size_t = 0
	var tagKeyPtr *C.envoy_dynamic_module_type_module_buffer = nil
	if len(tagKeyViews) > 0 {
		tagKeyPtr = unsafe.SliceData(tagKeyViews)
	}

	result := C.envoy_dynamic_module_callback_http_filter_config_define_gauge(
		h.hostConfigPtr,
		stringToModuleBuffer(name),
		tagKeyPtr,
		(C.size_t)(len(tagKeyViews)),
		&metricID,
	)

	runtime.KeepAlive(name)
	runtime.KeepAlive(tagKeys)
	runtime.KeepAlive(tagKeyViews)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymConfigHandle) DefineCounter(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	// Prepare tag keys.
	tagKeyViews := stringArrayToModuleBufferSlice(tagKeys)

	var metricID C.size_t = 0
	var tagKeyPtr *C.envoy_dynamic_module_type_module_buffer = nil
	if len(tagKeyViews) > 0 {
		tagKeyPtr = unsafe.SliceData(tagKeyViews)
	}

	result := C.envoy_dynamic_module_callback_http_filter_config_define_counter(
		h.hostConfigPtr,
		stringToModuleBuffer(name),
		tagKeyPtr,
		(C.size_t)(len(tagKeyViews)),
		&metricID,
	)

	runtime.KeepAlive(name)
	runtime.KeepAlive(tagKeys)
	runtime.KeepAlive(tagKeyViews)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymConfigHandle) RecordHistogramValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_config_record_histogram_value(
		h.hostConfigPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymConfigHandle) SetGaugeValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_config_set_gauge(
		h.hostConfigPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymConfigHandle) IncrementGaugeValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_config_increment_gauge(
		h.hostConfigPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymConfigHandle) DecrementGaugeValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_config_decrement_gauge(
		h.hostConfigPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymConfigHandle) IncrementCounterValue(id shared.MetricID,
	value uint64, tagsValues ...string) shared.MetricsResult {
	// Prepare tag values.
	tagValueViews := stringArrayToModuleBufferSlice(tagsValues)
	ret := C.envoy_dynamic_module_callback_http_filter_config_increment_counter(
		h.hostConfigPtr,
		(C.size_t)(uint64(id)),
		unsafe.SliceData(tagValueViews),
		(C.size_t)(len(tagValueViews)),
		(C.uint64_t)(value),
	)
	runtime.KeepAlive(tagsValues)
	runtime.KeepAlive(tagValueViews)
	return shared.MetricsResult(ret)
}

func (h *dymConfigHandle) SubscribeGenericSecret(
	name string, sdsConfigSource string,
) shared.GenericSecretID {
	id := C.envoy_dynamic_module_callback_http_filter_config_generic_secret_subscribe(
		h.hostConfigPtr,
		stringToModuleBuffer(name),
		// An empty buffer tells Envoy to resolve the name as a static secret.
		stringToModuleBuffer(sdsConfigSource),
	)
	runtime.KeepAlive(name)
	runtime.KeepAlive(sdsConfigSource)
	// 0 is reserved to signal that the subscription could not be created.
	return shared.GenericSecretID(uint64(id))
}

func (h *dymConfigHandle) GetGenericSecret(
	id shared.GenericSecretID,
) (shared.UnsafeEnvoyBuffer, bool) {
	var value C.envoy_dynamic_module_type_envoy_buffer
	ok := C.envoy_dynamic_module_callback_http_filter_config_get_generic_secret(
		h.hostConfigPtr,
		(C.size_t)(uint64(id)),
		&value,
	)
	if !bool(ok) {
		return shared.UnsafeEnvoyBuffer{}, false
	}
	return envoyBufferToUnsafeEnvoyBuffer(value), true
}

func (h *dymConfigHandle) GetLoadShedPoint(name string) shared.LoadShedPoint {
	loadShedPoint := C.envoy_dynamic_module_callback_http_filter_config_get_load_shed_point(
		h.hostConfigPtr,
		stringToModuleBuffer(name),
	)
	runtime.KeepAlive(name)
	return newLoadShedPoint(loadShedPoint)
}

func (h *dymConfigHandle) HttpCallout(
	cluster string, headers [][2]string, body []byte, timeoutMs uint64,
	cb shared.HttpCalloutCallback) (shared.HttpCalloutInitResult, uint64) {
	headerViews := headersToModuleHttpHeaderSlice(headers)
	var calloutID C.uint64_t = 0

	result := C.envoy_dynamic_module_callback_http_filter_config_http_callout(
		h.hostConfigPtr,
		&calloutID,
		stringToModuleBuffer(cluster),
		unsafe.SliceData(headerViews),
		(C.size_t)(len(headerViews)),
		bytesToModuleBuffer(body),
		(C.uint64_t)(timeoutMs),
	)

	runtime.KeepAlive(cluster)
	runtime.KeepAlive(headers)
	runtime.KeepAlive(body)
	runtime.KeepAlive(headerViews)

	goResult := shared.HttpCalloutInitResult(result)
	if goResult != shared.HttpCalloutInitSuccess {
		return goResult, 0
	}

	if h.calloutCallbacks == nil {
		h.calloutCallbacks = make(map[uint64]shared.HttpCalloutCallback)
	}
	h.calloutCallbacks[uint64(calloutID)] = cb

	return goResult, uint64(calloutID)
}

func (h *dymConfigHandle) StartHttpStream(
	cluster string, headers [][2]string, body []byte, endOfStream bool, timeoutMs uint64,
	cb shared.HttpStreamCallback) (shared.HttpCalloutInitResult, uint64) {
	headerViews := headersToModuleHttpHeaderSlice(headers)
	var streamID C.uint64_t = 0

	result := C.envoy_dynamic_module_callback_http_filter_config_start_http_stream(
		h.hostConfigPtr,
		&streamID,
		stringToModuleBuffer(cluster),
		unsafe.SliceData(headerViews),
		(C.size_t)(len(headerViews)),
		bytesToModuleBuffer(body),
		(C.bool)(endOfStream),
		(C.uint64_t)(timeoutMs),
	)

	runtime.KeepAlive(cluster)
	runtime.KeepAlive(headers)
	runtime.KeepAlive(body)
	runtime.KeepAlive(headerViews)

	goResult := shared.HttpCalloutInitResult(result)
	if goResult != shared.HttpCalloutInitSuccess {
		return goResult, 0
	}

	if h.streamCallbacks == nil {
		h.streamCallbacks = make(map[uint64]shared.HttpStreamCallback)
	}
	h.streamCallbacks[uint64(streamID)] = cb

	return goResult, uint64(streamID)
}

func (h *dymConfigHandle) SendHttpStreamData(streamID uint64, data []byte, endOfStream bool) bool {
	ret := C.envoy_dynamic_module_callback_http_filter_config_stream_send_data(
		h.hostConfigPtr,
		(C.uint64_t)(streamID),
		bytesToModuleBuffer(data),
		(C.bool)(endOfStream),
	)
	runtime.KeepAlive(data)
	return bool(ret)
}

func (h *dymConfigHandle) SendHttpStreamTrailers(streamID uint64, trailers [][2]string) bool {
	trailerViews := headersToModuleHttpHeaderSlice(trailers)
	ret := C.envoy_dynamic_module_callback_http_filter_config_stream_send_trailers(
		h.hostConfigPtr,
		(C.uint64_t)(streamID),
		unsafe.SliceData(trailerViews),
		(C.size_t)(len(trailerViews)),
	)
	runtime.KeepAlive(trailers)
	runtime.KeepAlive(trailerViews)
	return bool(ret)
}

func (h *dymConfigHandle) ResetHttpStream(streamID uint64) {
	C.envoy_dynamic_module_callback_http_filter_config_reset_http_stream(
		h.hostConfigPtr,
		(C.uint64_t)(streamID),
	)
}

func (h *dymConfigHandle) GetScheduler() shared.Scheduler {
	if h.scheduler == nil {
		// The scheduler is created lazily and should never be nil
		// in practice. But it will be nil in mock tests.
		schedulerPtr := C.envoy_dynamic_module_callback_http_filter_config_scheduler_new(
			h.hostConfigPtr)
		h.scheduler = newDymScheduler(
			unsafe.Pointer(schedulerPtr),
			func(schedulerPtr unsafe.Pointer, taskID C.uint64_t) {
				C.envoy_dynamic_module_callback_http_filter_config_scheduler_commit(
					(C.envoy_dynamic_module_type_http_filter_config_scheduler_module_ptr)(schedulerPtr),
					taskID,
				)
			},
		)

		runtime.SetFinalizer(h.scheduler, func(s *dymScheduler) {
			C.envoy_dynamic_module_callback_http_filter_config_scheduler_delete(
				(C.envoy_dynamic_module_type_http_filter_config_scheduler_module_ptr)(s.schedulerPtr),
			)
		})
	}
	return h.scheduler
}

type dymRouteConfigHandle struct {
	dymCommonHandle
}

func (h *dymRouteConfigHandle) Log(level shared.LogLevel, format string, args ...any) {
	hostLog(level, format, args)
}

func (h *dymRouteConfigHandle) DefineHistogram(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	return 0, shared.MetricsFrozen
}

func (h *dymRouteConfigHandle) DefineGauge(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	return 0, shared.MetricsFrozen
}

func (h *dymRouteConfigHandle) DefineCounter(name string,
	tagKeys ...string) (shared.MetricID, shared.MetricsResult) {
	return 0, shared.MetricsFrozen
}

//export envoy_dynamic_module_on_program_init
func envoy_dynamic_module_on_program_init() (version C.envoy_dynamic_module_type_abi_version_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_program_init", nil, &version)
	return C.envoy_dynamic_module_type_abi_version_module_ptr(C.envoy_dynamic_modules_abi_version)
}

//export envoy_dynamic_module_go_sdk_filter_state_object_destroy
func envoy_dynamic_module_go_sdk_filter_state_object_destroy(
	object C.envoy_dynamic_module_type_filter_state_object_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_go_sdk_filter_state_object_destroy")
	handle := cgo.Handle(uintptr(unsafe.Pointer(object)))
	value := handle.Value()
	handle.Delete()
	if destroyer, ok := value.(shared.FilterStateObjectDestroyer); ok {
		destroyer.OnFilterStateObjectDestroy()
	}
}

//export envoy_dynamic_module_on_http_filter_config_new
func envoy_dynamic_module_on_http_filter_config_new(
	hostConfigPtr C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	name C.envoy_dynamic_module_type_envoy_buffer,
	config C.envoy_dynamic_module_type_envoy_buffer,
) (modulePtr C.envoy_dynamic_module_type_http_filter_config_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_http_filter_config_new", nil, &modulePtr)
	nameString := envoyBufferToStringUnsafe(name)
	configBytes := envoyBufferToBytesUnsafe(config)

	configHandle := &dymConfigHandle{hostConfigPtr: hostConfigPtr}
	factory, err := sdk.NewHttpFilterFactory(configHandle, nameString, configBytes)
	if err != nil || factory == nil {
		configHandle.Log(shared.LogLevelWarn, "Failed to load configuration: %v", err)
		return nil
	}
	configPtr := configManager.record(&httpFilterConfigWrapper{pluginFactory: factory, configHandle: configHandle})
	return C.envoy_dynamic_module_type_http_filter_config_module_ptr(configPtr)
}

//export envoy_dynamic_module_on_http_filter_config_destroy
func envoy_dynamic_module_on_http_filter_config_destroy(
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_destroy")
	factoryWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if factoryWrapper == nil {
		return
	}
	factoryWrapper.configHandle.scheduler = nil
	factoryWrapper.pluginFactory.OnDestroy()
	configManager.remove(unsafe.Pointer(configPtr))
}

//export envoy_dynamic_module_on_http_filter_per_route_config_new
func envoy_dynamic_module_on_http_filter_per_route_config_new(
	name C.envoy_dynamic_module_type_envoy_buffer,
	config C.envoy_dynamic_module_type_envoy_buffer,
) (modulePtr C.envoy_dynamic_module_type_http_filter_per_route_config_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_http_filter_per_route_config_new", nil, &modulePtr)
	nameStr := envoyBufferToStringUnsafe(name)
	configBytes := envoyBufferToBytesUnsafe(config)

	// The route config handle only make logging available.
	configHandle := &dymRouteConfigHandle{}

	configFactory := sdk.GetHttpFilterConfigFactory(nameStr)
	if configFactory == nil {
		configHandle.Log(shared.LogLevelWarn,
			"Failed to load configuration: no factory for %s", nameStr)
		return nil
	}
	parsedConfig, err := configFactory.CreatePerRoute(configBytes)
	if err != nil || parsedConfig == nil {
		configHandle.Log(shared.LogLevelWarn,
			"Failed to load per-route configuration: %v", err)
		return nil
	}

	configPtr := configPerRouteManager.record(&httpFilterConfigWrapperPerRoute{config: parsedConfig})
	return C.envoy_dynamic_module_type_http_filter_per_route_config_module_ptr(configPtr)
}

//export envoy_dynamic_module_on_http_filter_per_route_config_destroy
func envoy_dynamic_module_on_http_filter_per_route_config_destroy(
	configPtr C.envoy_dynamic_module_type_http_filter_per_route_config_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_per_route_config_destroy")
	configPerRouteManager.remove(unsafe.Pointer(configPtr))
}

//export envoy_dynamic_module_on_http_filter_new
func envoy_dynamic_module_on_http_filter_new(
	pluginConfigPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	hostPluginPtr C.envoy_dynamic_module_type_http_filter_envoy_ptr,
) (modulePtr C.envoy_dynamic_module_type_http_filter_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_http_filter_new", nil, &modulePtr)
	factoryWrapper := configManager.unwrap(unsafe.Pointer(pluginConfigPtr))
	if factoryWrapper == nil {
		return nil
	}

	// Create the plugin wrapper.

	pluginWrapper := newDymStreamPluginHandle(hostPluginPtr)
	// No stream complete hook reaches a wrapper Envoy did not get, so release what Create stored
	// when it returns no filter or panics. This runs before the panic barrier above.
	defer func() {
		if modulePtr == nil {
			pluginWrapper.releaseFailedCreateData()
		}
	}()
	pluginWrapper.plugin = factoryWrapper.pluginFactory.Create(pluginWrapper)
	if pluginWrapper.plugin == nil {
		// Envoy answers a stream whose filter it could not create with a 500.
		pluginWrapper.Log(shared.LogLevelWarn, "http filter factory returned no filter, failing the stream")
		return nil
	}
	pluginPtr := pluginManager.record(pluginWrapper)
	return C.envoy_dynamic_module_type_http_filter_module_ptr(pluginPtr)
}

//export envoy_dynamic_module_on_http_filter_destroy
func envoy_dynamic_module_on_http_filter_destroy(
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_destroy")
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamDestoried {
		return
	}
	pluginWrapper.streamDestoried = true
	// Deferred so that a panic in OnDestroy does not leak the filter.
	defer pluginManager.remove(unsafe.Pointer(pluginPtr))
	if pluginWrapper.plugin != nil {
		pluginWrapper.plugin.OnDestroy()
	}
}

//export envoy_dynamic_module_on_http_filter_request_headers
func envoy_dynamic_module_on_http_filter_request_headers(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	endOfStream C.bool,
) (status C.envoy_dynamic_module_type_on_http_filter_request_headers_status) {
	// Get the plugin wrapper.
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil {
		return 0
	}
	if pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration
	}
	defer guardHttpFilterHook("envoy_dynamic_module_on_http_filter_request_headers", pluginWrapper,
		httpHookFailureLocalReply,
		C.envoy_dynamic_module_type_on_http_filter_request_headers_status_StopIteration, &status)

	return C.envoy_dynamic_module_type_on_http_filter_request_headers_status(
		pluginWrapper.plugin.OnRequestHeaders(&pluginWrapper.requestHeaderMap, bool(endOfStream)))
}

//export envoy_dynamic_module_on_http_filter_request_body
func envoy_dynamic_module_on_http_filter_request_body(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	endOfStream C.bool,
) (status C.envoy_dynamic_module_type_on_http_filter_request_body_status) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil {
		return 0
	}
	if pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer
	}
	defer guardHttpFilterHook("envoy_dynamic_module_on_http_filter_request_body", pluginWrapper,
		httpHookFailureLocalReply,
		C.envoy_dynamic_module_type_on_http_filter_request_body_status_StopIterationNoBuffer, &status)
	return C.envoy_dynamic_module_type_on_http_filter_request_body_status(
		pluginWrapper.plugin.OnRequestBody(&pluginWrapper.receivedRequestBody, bool(endOfStream)))
}

//export envoy_dynamic_module_on_http_filter_request_trailers
func envoy_dynamic_module_on_http_filter_request_trailers(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
) (status C.envoy_dynamic_module_type_on_http_filter_request_trailers_status) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil {
		return 0
	}
	if pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration
	}
	defer guardHttpFilterHook("envoy_dynamic_module_on_http_filter_request_trailers", pluginWrapper,
		httpHookFailureLocalReply,
		C.envoy_dynamic_module_type_on_http_filter_request_trailers_status_StopIteration, &status)
	return C.envoy_dynamic_module_type_on_http_filter_request_trailers_status(
		pluginWrapper.plugin.OnRequestTrailers(&pluginWrapper.requestTrailerMap))
}

//export envoy_dynamic_module_on_http_filter_response_headers
func envoy_dynamic_module_on_http_filter_response_headers(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	endOfStream C.bool,
) (status C.envoy_dynamic_module_type_on_http_filter_response_headers_status) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil || pluginWrapper.localResponseSent {
		return 0
	}
	if pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration
	}
	defer guardHttpFilterHook("envoy_dynamic_module_on_http_filter_response_headers", pluginWrapper,
		httpHookFailureResetStream,
		C.envoy_dynamic_module_type_on_http_filter_response_headers_status_StopIteration, &status)
	return C.envoy_dynamic_module_type_on_http_filter_response_headers_status(
		pluginWrapper.plugin.OnResponseHeaders(&pluginWrapper.responseHeaderMap, bool(endOfStream)))
}

//export envoy_dynamic_module_on_http_filter_response_body
func envoy_dynamic_module_on_http_filter_response_body(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	endOfStream C.bool,
) (status C.envoy_dynamic_module_type_on_http_filter_response_body_status) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil || pluginWrapper.localResponseSent {
		return 0
	}
	if pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer
	}
	defer guardHttpFilterHook("envoy_dynamic_module_on_http_filter_response_body", pluginWrapper,
		httpHookFailureResetStream,
		C.envoy_dynamic_module_type_on_http_filter_response_body_status_StopIterationNoBuffer, &status)
	return C.envoy_dynamic_module_type_on_http_filter_response_body_status(
		pluginWrapper.plugin.OnResponseBody(&pluginWrapper.receivedResponseBody, bool(endOfStream)))
}

//export envoy_dynamic_module_on_http_filter_response_trailers
func envoy_dynamic_module_on_http_filter_response_trailers(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
) (status C.envoy_dynamic_module_type_on_http_filter_response_trailers_status) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil || pluginWrapper.localResponseSent {
		return 0
	}
	if pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration
	}
	defer guardHttpFilterHook("envoy_dynamic_module_on_http_filter_response_trailers", pluginWrapper,
		httpHookFailureResetStream,
		C.envoy_dynamic_module_type_on_http_filter_response_trailers_status_StopIteration, &status)
	return C.envoy_dynamic_module_type_on_http_filter_response_trailers_status(
		pluginWrapper.plugin.OnResponseTrailers(&pluginWrapper.responseTrailerMap))
}

//export envoy_dynamic_module_on_http_filter_stream_complete
func envoy_dynamic_module_on_http_filter_stream_complete(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_stream_complete")
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil {
		return
	}
	pluginWrapper.streamCompleted = true
	pluginWrapper.clearData()
	pluginWrapper.scheduler = nil
	if !pluginWrapper.failed {
		pluginWrapper.plugin.OnStreamComplete()
	}
}

//export envoy_dynamic_module_on_http_filter_scheduled
func envoy_dynamic_module_on_http_filter_scheduled(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	taskID C.uint64_t,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted {
		return
	}
	if taskID == httpFailureEventID {
		pluginWrapper.endFailedStream(pluginWrapper.deferredFailure)
		return
	}
	if pluginWrapper.failed || pluginWrapper.scheduler == nil {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_scheduled", pluginWrapper)
	pluginWrapper.scheduler.onScheduled(uint64(taskID))
}

//export envoy_dynamic_module_on_http_filter_http_callout_done
func envoy_dynamic_module_on_http_filter_http_callout_done(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	calloutID C.uint64_t,
	result C.envoy_dynamic_module_type_http_callout_result,
	headers *C.envoy_dynamic_module_type_envoy_http_header,
	headersSize C.size_t,
	chunks *C.envoy_dynamic_module_type_envoy_buffer,
	chunksSize C.size_t,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_http_callout_done", pluginWrapper)

	// Prepare headers and body chunks.
	resultHeaders := envoyHttpHeaderSliceToUnsafeHeaderSlice(unsafe.Slice(headers, int(headersSize)))
	resultChunks := envoyBufferSliceToUnsafeEnvoyBufferSlice(unsafe.Slice(chunks, int(chunksSize)))

	cb := pluginWrapper.calloutCallbacks[uint64(calloutID)]
	if cb != nil {
		delete(pluginWrapper.calloutCallbacks, uint64(calloutID))
		cb.OnHttpCalloutDone(uint64(calloutID),
			shared.HttpCalloutResult(result),
			resultHeaders,
			resultChunks,
		)
	}
}

//export envoy_dynamic_module_on_http_filter_http_stream_headers
func envoy_dynamic_module_on_http_filter_http_stream_headers(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	streamID C.uint64_t,
	headers *C.envoy_dynamic_module_type_envoy_http_header,
	headersSize C.size_t,
	endOfStream C.bool,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_http_stream_headers", pluginWrapper)

	// Prepare headers.
	resultHeaders := envoyHttpHeaderSliceToUnsafeHeaderSlice(unsafe.Slice(headers, int(headersSize)))

	cb := pluginWrapper.streamCallbacks[uint64(streamID)]
	if cb != nil {
		cb.OnHttpStreamHeaders(uint64(streamID), resultHeaders, bool(endOfStream))
	}
}

//export envoy_dynamic_module_on_http_filter_http_stream_data
func envoy_dynamic_module_on_http_filter_http_stream_data(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	streamID C.uint64_t,
	chunks C.ConstEnvoyBufferPtr,
	chunksSize C.size_t,
	endOfStream C.bool,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_http_stream_data", pluginWrapper)

	// Prepare data.
	resultData := envoyBufferSliceToUnsafeEnvoyBufferSlice(unsafe.Slice(chunks, int(chunksSize)))

	cb := pluginWrapper.streamCallbacks[uint64(streamID)]
	if cb != nil {
		cb.OnHttpStreamData(uint64(streamID), resultData, bool(endOfStream))
	}
}

//export envoy_dynamic_module_on_http_filter_http_stream_trailers
func envoy_dynamic_module_on_http_filter_http_stream_trailers(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	streamID C.uint64_t,
	trailers *C.envoy_dynamic_module_type_envoy_http_header,
	trailersSize C.size_t,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_http_stream_trailers", pluginWrapper)

	// Prepare trailers.
	resultTrailers := envoyHttpHeaderSliceToUnsafeHeaderSlice(unsafe.Slice(trailers, int(trailersSize)))

	cb := pluginWrapper.streamCallbacks[uint64(streamID)]
	if cb != nil {
		cb.OnHttpStreamTrailers(uint64(streamID), resultTrailers)
	}
}

//export envoy_dynamic_module_on_http_filter_http_stream_complete
func envoy_dynamic_module_on_http_filter_http_stream_complete(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	streamID C.uint64_t,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_http_stream_complete", pluginWrapper)

	cb := pluginWrapper.streamCallbacks[uint64(streamID)]
	if cb != nil {
		delete(pluginWrapper.streamCallbacks, uint64(streamID))
		cb.OnHttpStreamComplete(uint64(streamID))
	}
}

//export envoy_dynamic_module_on_http_filter_http_stream_reset
func envoy_dynamic_module_on_http_filter_http_stream_reset(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
	streamID C.uint64_t,
	reason C.envoy_dynamic_module_type_http_stream_reset_reason,
) {
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}
	defer guardHttpFilterVoidHook("envoy_dynamic_module_on_http_filter_http_stream_reset", pluginWrapper)

	cb := pluginWrapper.streamCallbacks[uint64(streamID)]
	if cb != nil {
		delete(pluginWrapper.streamCallbacks, uint64(streamID))
		cb.OnHttpStreamReset(uint64(streamID), shared.HttpStreamResetReason(reason))
	}
}

//export envoy_dynamic_module_on_http_filter_downstream_above_write_buffer_high_watermark
func envoy_dynamic_module_on_http_filter_downstream_above_write_buffer_high_watermark(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_downstream_above_write_buffer_high_watermark")
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}

	if pluginWrapper.downstreamWatermarkCallbacks != nil {
		enterHttpWatermarkHook()
		defer leaveHttpWatermarkHook()
		pluginWrapper.downstreamWatermarkCallbacks.OnAboveWriteBufferHighWatermark()
	}
}

//export envoy_dynamic_module_on_http_filter_downstream_below_write_buffer_low_watermark
func envoy_dynamic_module_on_http_filter_downstream_below_write_buffer_low_watermark(
	_ C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	pluginPtr C.envoy_dynamic_module_type_http_filter_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_downstream_below_write_buffer_low_watermark")
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(pluginPtr))
	if pluginWrapper == nil || pluginWrapper.streamCompleted || pluginWrapper.failed {
		return
	}

	if pluginWrapper.downstreamWatermarkCallbacks != nil {
		enterHttpWatermarkHook()
		defer leaveHttpWatermarkHook()
		pluginWrapper.downstreamWatermarkCallbacks.OnBelowWriteBufferLowWatermark()
	}
}

//export envoy_dynamic_module_on_http_filter_local_reply
func envoy_dynamic_module_on_http_filter_local_reply(
	filter_envoy_ptr C.envoy_dynamic_module_type_http_filter_envoy_ptr,
	filter_module_ptr C.envoy_dynamic_module_type_http_filter_module_ptr,
	response_code C.uint32_t,
	details C.envoy_dynamic_module_type_envoy_buffer,
	reset_imminent C.bool,
) C.envoy_dynamic_module_type_on_http_filter_local_reply_status {
	_ = filter_envoy_ptr
	pluginWrapper := pluginManager.unwrap(unsafe.Pointer(filter_module_ptr))
	if pluginWrapper == nil || pluginWrapper.plugin == nil || pluginWrapper.failed {
		return C.envoy_dynamic_module_type_on_http_filter_local_reply_status(
			shared.LocalReplyStatusContinue,
		)
	}

	ownReply := pluginWrapper.localResponseSent
	status := func() (status shared.LocalReplyStatus) {
		defer recovery.Export("envoy_dynamic_module_on_http_filter_local_reply",
			shared.LocalReplyStatusContinue, &status)
		return pluginWrapper.plugin.OnLocalReply(
			uint32(response_code),
			envoyBufferToUnsafeEnvoyBuffer(details),
			bool(reset_imminent),
		)
	}()
	if pluginWrapper.failed {
		status = failedLocalReplyStatus(status, ownReply)
	}
	return C.envoy_dynamic_module_type_on_http_filter_local_reply_status(status)
}

//export envoy_dynamic_module_on_http_filter_config_http_callout_done
func envoy_dynamic_module_on_http_filter_config_http_callout_done(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	calloutID C.uint64_t,
	result C.envoy_dynamic_module_type_http_callout_result,
	headers *C.envoy_dynamic_module_type_envoy_http_header,
	headersSize C.size_t,
	chunks *C.envoy_dynamic_module_type_envoy_buffer,
	chunksSize C.size_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_http_callout_done")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	resultHeaders := envoyHttpHeaderSliceToUnsafeHeaderSlice(unsafe.Slice(headers, int(headersSize)))
	resultChunks := envoyBufferSliceToUnsafeEnvoyBufferSlice(unsafe.Slice(chunks, int(chunksSize)))

	cb := ch.calloutCallbacks[uint64(calloutID)]
	if cb != nil {
		delete(ch.calloutCallbacks, uint64(calloutID))
		cb.OnHttpCalloutDone(uint64(calloutID), shared.HttpCalloutResult(result), resultHeaders, resultChunks)
	}
}

//export envoy_dynamic_module_on_http_filter_config_http_stream_headers
func envoy_dynamic_module_on_http_filter_config_http_stream_headers(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	streamID C.uint64_t,
	headers *C.envoy_dynamic_module_type_envoy_http_header,
	headersSize C.size_t,
	endOfStream C.bool,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_http_stream_headers")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	resultHeaders := envoyHttpHeaderSliceToUnsafeHeaderSlice(unsafe.Slice(headers, int(headersSize)))

	cb := ch.streamCallbacks[uint64(streamID)]
	if cb != nil {
		cb.OnHttpStreamHeaders(uint64(streamID), resultHeaders, bool(endOfStream))
	}
}

//export envoy_dynamic_module_on_http_filter_config_http_stream_data
func envoy_dynamic_module_on_http_filter_config_http_stream_data(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	streamID C.uint64_t,
	chunks C.ConstEnvoyBufferPtr,
	chunksSize C.size_t,
	endOfStream C.bool,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_http_stream_data")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	resultData := envoyBufferSliceToUnsafeEnvoyBufferSlice(unsafe.Slice(chunks, int(chunksSize)))

	cb := ch.streamCallbacks[uint64(streamID)]
	if cb != nil {
		cb.OnHttpStreamData(uint64(streamID), resultData, bool(endOfStream))
	}
}

//export envoy_dynamic_module_on_http_filter_config_http_stream_trailers
func envoy_dynamic_module_on_http_filter_config_http_stream_trailers(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	streamID C.uint64_t,
	trailers *C.envoy_dynamic_module_type_envoy_http_header,
	trailersSize C.size_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_http_stream_trailers")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	resultTrailers := envoyHttpHeaderSliceToUnsafeHeaderSlice(unsafe.Slice(trailers, int(trailersSize)))

	cb := ch.streamCallbacks[uint64(streamID)]
	if cb != nil {
		cb.OnHttpStreamTrailers(uint64(streamID), resultTrailers)
	}
}

//export envoy_dynamic_module_on_http_filter_config_http_stream_complete
func envoy_dynamic_module_on_http_filter_config_http_stream_complete(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	streamID C.uint64_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_http_stream_complete")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	cb := ch.streamCallbacks[uint64(streamID)]
	if cb != nil {
		delete(ch.streamCallbacks, uint64(streamID))
		cb.OnHttpStreamComplete(uint64(streamID))
	}
}

//export envoy_dynamic_module_on_http_filter_config_http_stream_reset
func envoy_dynamic_module_on_http_filter_config_http_stream_reset(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	streamID C.uint64_t,
	reason C.envoy_dynamic_module_type_http_stream_reset_reason,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_http_stream_reset")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	cb := ch.streamCallbacks[uint64(streamID)]
	if cb != nil {
		delete(ch.streamCallbacks, uint64(streamID))
		cb.OnHttpStreamReset(uint64(streamID), shared.HttpStreamResetReason(reason))
	}
}

//export envoy_dynamic_module_on_http_filter_config_scheduled
func envoy_dynamic_module_on_http_filter_config_scheduled(
	_ C.envoy_dynamic_module_type_http_filter_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_http_filter_config_module_ptr,
	taskID C.uint64_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_http_filter_config_scheduled")
	configWrapper := configManager.unwrap(unsafe.Pointer(configPtr))
	if configWrapper == nil || configWrapper.configHandle == nil {
		return
	}
	ch := configWrapper.configHandle

	if ch.scheduler != nil {
		ch.scheduler.onScheduled(uint64(taskID))
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////////
// Stats Sink
////////////////////////////////////////////////////////////////////////////////////////////////////

// statSinkWrapper holds the per-config Go state that must stay alive for as
// long as Envoy keeps the in-module config pointer. It is kept alive by
// statSinkConfigManager, which also maps the pointer back to the wrapper.
type statSinkWrapper struct {
	sink   shared.StatSink
	handle *dymStatSinkHandle
}

// dymStatSinkHandle implements shared.StatSinkHandle. It carries the Envoy-side
// configuration pointer used to define and set gauges and, lazily, a scheduler
// whose committed tasks run on the main thread.
type dymStatSinkHandle struct {
	dymCommonHandle

	hostConfigPtr C.envoy_dynamic_module_type_stat_sink_config_envoy_ptr
	scheduler     *dymScheduler
}

func (h *dymStatSinkHandle) Log(level shared.LogLevel, format string, args ...any) {
	hostLog(level, format, args)
}

func (h *dymStatSinkHandle) DefineGauge(name string) (shared.MetricID, shared.MetricsResult) {
	var metricID C.size_t = 0
	result := C.envoy_dynamic_module_callback_stat_sink_config_define_gauge(
		h.hostConfigPtr,
		stringToModuleBuffer(name),
		&metricID,
	)
	runtime.KeepAlive(name)
	return shared.MetricID(metricID), shared.MetricsResult(result)
}

func (h *dymStatSinkHandle) SetGauge(id shared.MetricID, value uint64) shared.MetricsResult {
	return shared.MetricsResult(C.envoy_dynamic_module_callback_stat_sink_config_set_gauge(
		h.hostConfigPtr,
		C.size_t(id),
		C.uint64_t(value),
	))
}

func (h *dymStatSinkHandle) GetScheduler() shared.Scheduler {
	if h.scheduler == nil {
		// The scheduler is created lazily and should never be nil in
		// practice. But it will be nil in mock tests.
		schedulerPtr := C.envoy_dynamic_module_callback_stat_sink_config_scheduler_new(
			h.hostConfigPtr)
		h.scheduler = newDymScheduler(
			unsafe.Pointer(schedulerPtr),
			func(schedulerPtr unsafe.Pointer, taskID C.uint64_t) {
				C.envoy_dynamic_module_callback_stat_sink_config_scheduler_commit(
					(C.envoy_dynamic_module_type_stat_sink_config_scheduler_module_ptr)(schedulerPtr),
					taskID,
				)
			},
		)
		runtime.SetFinalizer(h.scheduler, func(s *dymScheduler) {
			C.envoy_dynamic_module_callback_stat_sink_config_scheduler_delete(
				(C.envoy_dynamic_module_type_stat_sink_config_scheduler_module_ptr)(s.schedulerPtr),
			)
		})
	}
	return h.scheduler
}

// dymMetricSnapshot implements shared.MetricSnapshot by delegating to the
// Envoy callbacks. It is a short-lived value constructed once per OnFlush call
// and discarded when OnFlush returns. The underlying Envoy pointer is only
// valid during that window.
type dymMetricSnapshot struct {
	snapshotPtr C.envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr
}

func (s *dymMetricSnapshot) CounterCount() uint64 {
	return uint64(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_count(s.snapshotPtr))
}

func (s *dymMetricSnapshot) GetCounter(index uint64, name []byte) ([]byte, shared.CounterValue, bool) {
	var value, delta C.uint64_t
	name, ok := buffer.Fill(name, func(buf []byte) (uint64, bool) {
		var size C.size_t
		ret := C.envoy_dynamic_module_callback_stat_sink_snapshot_get_counter(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), &size, &value, &delta,
		)
		runtime.KeepAlive(buf)
		return uint64(size), bool(ret)
	})
	if !ok {
		return name, shared.CounterValue{}, false
	}
	return name, shared.CounterValue{Value: uint64(value), Delta: uint64(delta)}, true
}

func (s *dymMetricSnapshot) GaugeCount() uint64 {
	return uint64(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_count(s.snapshotPtr))
}

func (s *dymMetricSnapshot) GetGauge(index uint64, name []byte) ([]byte, uint64, bool) {
	var value C.uint64_t
	name, ok := buffer.Fill(name, func(buf []byte) (uint64, bool) {
		var size C.size_t
		ret := C.envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), &size, &value,
		)
		runtime.KeepAlive(buf)
		return uint64(size), bool(ret)
	})
	if !ok {
		return name, 0, false
	}
	return name, uint64(value), true
}

func (s *dymMetricSnapshot) TextReadoutCount() uint64 {
	return uint64(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_count(s.snapshotPtr))
}

func (s *dymMetricSnapshot) GetTextReadout(index uint64, name, value []byte) ([]byte, []byte, bool) {
	return buffer.FillTwo(name, value, func(nameBuf, valueBuf []byte) (uint64, uint64, bool) {
		var nameSize, valueSize C.size_t
		ret := C.envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout(
			s.snapshotPtr, C.size_t(index),
			sliceDataPtr(nameBuf), C.size_t(cap(nameBuf)), &nameSize,
			sliceDataPtr(valueBuf), C.size_t(cap(valueBuf)), &valueSize,
		)
		runtime.KeepAlive(nameBuf)
		runtime.KeepAlive(valueBuf)
		return uint64(nameSize), uint64(valueSize), bool(ret)
	})
}

func (s *dymMetricSnapshot) HistogramCount() uint64 {
	return uint64(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_count(s.snapshotPtr))
}

func (s *dymMetricSnapshot) GetHistogram(index uint64, name []byte) ([]byte, shared.HistogramValue, bool) {
	var sampleCount C.uint64_t
	var sampleSum C.double
	name, ok := buffer.Fill(name, func(buf []byte) (uint64, bool) {
		var size C.size_t
		ret := C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), &size, &sampleCount,
			&sampleSum,
		)
		runtime.KeepAlive(buf)
		return uint64(size), bool(ret)
	})
	if !ok {
		return name, shared.HistogramValue{}, false
	}
	return name, shared.HistogramValue{SampleCount: uint64(sampleCount), SampleSum: float64(sampleSum)}, true
}

func (s *dymMetricSnapshot) HistogramBucketCount(index uint64) uint64 {
	return uint64(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket_count(
		s.snapshotPtr, C.size_t(index),
	))
}

func (s *dymMetricSnapshot) GetHistogramBucket(index, bucketIndex uint64) (shared.HistogramBucket, bool) {
	var upperBound C.double
	var cumulativeCount C.uint64_t
	ret := C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_bucket(
		s.snapshotPtr, C.size_t(index), C.size_t(bucketIndex), &upperBound, &cumulativeCount,
	)
	if !bool(ret) {
		return shared.HistogramBucket{}, false
	}
	return shared.HistogramBucket{UpperBound: float64(upperBound), CumulativeCount: uint64(cumulativeCount)}, true
}

// snapshotTagExtractedName is the shared body of the per-type tag-extracted-name getters. The call
// closure invokes the type-specific Envoy callback and reports the full name size and whether the
// index was valid.
func snapshotTagExtractedName(name []byte, call func(buf []byte, size *C.size_t) bool) ([]byte, bool) {
	return buffer.Fill(name, func(buf []byte) (uint64, bool) {
		var size C.size_t
		ok := call(buf, &size)
		runtime.KeepAlive(buf)
		return uint64(size), ok
	})
}

// snapshotTagCount is the shared body of the per-type tag-count getters.
func snapshotTagCount(call func(count *C.size_t) bool) (uint64, bool) {
	var count C.size_t
	if !call(&count) {
		return 0, false
	}
	return uint64(count), true
}

// snapshotTag is the shared body of the per-type single-tag getters. The call closure invokes the
// type-specific Envoy callback and reports the full name and value sizes and whether both indices
// were valid.
func snapshotTag(
	name, value []byte,
	call func(nameBuf, valueBuf []byte, nameSize, valueSize *C.size_t) bool,
) ([]byte, []byte, bool) {
	return buffer.FillTwo(name, value, func(nameBuf, valueBuf []byte) (uint64, uint64, bool) {
		var nameSize, valueSize C.size_t
		ok := call(nameBuf, valueBuf, &nameSize, &valueSize)
		runtime.KeepAlive(nameBuf)
		runtime.KeepAlive(valueBuf)
		return uint64(nameSize), uint64(valueSize), ok
	})
}

func (s *dymMetricSnapshot) GetCounterTagExtractedName(index uint64, name []byte) ([]byte, bool) {
	return snapshotTagExtractedName(name, func(buf []byte, size *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_extracted_name(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), size))
	})
}

func (s *dymMetricSnapshot) CounterTagCount(index uint64) (uint64, bool) {
	return snapshotTagCount(func(count *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag_count(
			s.snapshotPtr, C.size_t(index), count))
	})
}

func (s *dymMetricSnapshot) GetCounterTag(index, tagIndex uint64, name, value []byte) ([]byte, []byte, bool) {
	return snapshotTag(name, value, func(nameBuf, valueBuf []byte, nameSize, valueSize *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_counter_tag(
			s.snapshotPtr, C.size_t(index), C.size_t(tagIndex),
			sliceDataPtr(nameBuf), C.size_t(cap(nameBuf)), nameSize,
			sliceDataPtr(valueBuf), C.size_t(cap(valueBuf)), valueSize))
	})
}

func (s *dymMetricSnapshot) GetGaugeTagExtractedName(index uint64, name []byte) ([]byte, bool) {
	return snapshotTagExtractedName(name, func(buf []byte, size *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_extracted_name(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), size))
	})
}

func (s *dymMetricSnapshot) GaugeTagCount(index uint64) (uint64, bool) {
	return snapshotTagCount(func(count *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag_count(
			s.snapshotPtr, C.size_t(index), count))
	})
}

func (s *dymMetricSnapshot) GetGaugeTag(index, tagIndex uint64, name, value []byte) ([]byte, []byte, bool) {
	return snapshotTag(name, value, func(nameBuf, valueBuf []byte, nameSize, valueSize *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_gauge_tag(
			s.snapshotPtr, C.size_t(index), C.size_t(tagIndex),
			sliceDataPtr(nameBuf), C.size_t(cap(nameBuf)), nameSize,
			sliceDataPtr(valueBuf), C.size_t(cap(valueBuf)), valueSize))
	})
}

func (s *dymMetricSnapshot) GetTextReadoutTagExtractedName(index uint64, name []byte) ([]byte, bool) {
	return snapshotTagExtractedName(name, func(buf []byte, size *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_extracted_name(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), size))
	})
}

func (s *dymMetricSnapshot) TextReadoutTagCount(index uint64) (uint64, bool) {
	return snapshotTagCount(func(count *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag_count(
			s.snapshotPtr, C.size_t(index), count))
	})
}

func (s *dymMetricSnapshot) GetTextReadoutTag(index, tagIndex uint64, name, value []byte) ([]byte, []byte, bool) {
	return snapshotTag(name, value, func(nameBuf, valueBuf []byte, nameSize, valueSize *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_text_readout_tag(
			s.snapshotPtr, C.size_t(index), C.size_t(tagIndex),
			sliceDataPtr(nameBuf), C.size_t(cap(nameBuf)), nameSize,
			sliceDataPtr(valueBuf), C.size_t(cap(valueBuf)), valueSize))
	})
}

func (s *dymMetricSnapshot) GetHistogramTagExtractedName(index uint64, name []byte) ([]byte, bool) {
	return snapshotTagExtractedName(name, func(buf []byte, size *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_extracted_name(
			s.snapshotPtr, C.size_t(index), sliceDataPtr(buf), C.size_t(cap(buf)), size))
	})
}

func (s *dymMetricSnapshot) HistogramTagCount(index uint64) (uint64, bool) {
	return snapshotTagCount(func(count *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag_count(
			s.snapshotPtr, C.size_t(index), count))
	})
}

func (s *dymMetricSnapshot) GetHistogramTag(index, tagIndex uint64, name, value []byte) ([]byte, []byte, bool) {
	return snapshotTag(name, value, func(nameBuf, valueBuf []byte, nameSize, valueSize *C.size_t) bool {
		return bool(C.envoy_dynamic_module_callback_stat_sink_snapshot_get_histogram_tag(
			s.snapshotPtr, C.size_t(index), C.size_t(tagIndex),
			sliceDataPtr(nameBuf), C.size_t(cap(nameBuf)), nameSize,
			sliceDataPtr(valueBuf), C.size_t(cap(valueBuf)), valueSize))
	})
}

// sliceDataPtr returns a pointer to the backing array of b for passing to Envoy, or nil when b
// has no capacity. Envoy treats a nil/zero-capacity buffer as a length query and writes nothing.
func sliceDataPtr(b []byte) *C.char {
	if cap(b) == 0 {
		return nil
	}
	return (*C.char)(unsafe.Pointer(unsafe.SliceData(b)))
}

// statSinkConfigManager keeps each statSinkWrapper alive for as long as Envoy
// holds the in-module config pointer and maps that pointer back to the wrapper.
// unwrap is lock-free, which matters because on_stat_sink_on_histogram_complete
// runs on worker threads for every histogram observation.
var statSinkConfigManager = newManager[statSinkWrapper]()

//export envoy_dynamic_module_on_stat_sink_config_new
func envoy_dynamic_module_on_stat_sink_config_new(
	configEnvoyPtr C.envoy_dynamic_module_type_stat_sink_config_envoy_ptr,
	name C.envoy_dynamic_module_type_envoy_buffer,
	config C.envoy_dynamic_module_type_envoy_buffer,
) (modulePtr C.envoy_dynamic_module_type_stat_sink_config_module_ptr) {
	defer recovery.Export("envoy_dynamic_module_on_stat_sink_config_new", nil, &modulePtr)
	nameString := envoyBufferToStringUnsafe(name)
	configBytes := envoyBufferToBytesUnsafe(config)

	handle := &dymStatSinkHandle{hostConfigPtr: configEnvoyPtr}
	sink, err := sdk.NewStatSink(handle, nameString, configBytes)
	if err != nil || sink == nil {
		handle.Log(shared.LogLevelWarn, "Failed to load stats sink configuration: %v", err)
		return nil
	}

	configPtr := statSinkConfigManager.record(&statSinkWrapper{sink: sink, handle: handle})
	return C.envoy_dynamic_module_type_stat_sink_config_module_ptr(configPtr)
}

//export envoy_dynamic_module_on_stat_sink_config_destroy
func envoy_dynamic_module_on_stat_sink_config_destroy(
	configPtr C.envoy_dynamic_module_type_stat_sink_config_module_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_stat_sink_config_destroy")
	wrapper := statSinkConfigManager.unwrap(unsafe.Pointer(configPtr))
	if wrapper == nil {
		return
	}
	// Drop the scheduler reference so its finalizer can release the Envoy-side resource. Envoy never
	// schedules another event for this config after destroy, so dropping the reference cannot strand a
	// task that would otherwise run.
	wrapper.handle.scheduler = nil
	wrapper.sink.OnDestroy()
	statSinkConfigManager.remove(unsafe.Pointer(configPtr))
}

//export envoy_dynamic_module_on_stat_sink_flush
func envoy_dynamic_module_on_stat_sink_flush(
	configPtr C.envoy_dynamic_module_type_stat_sink_config_module_ptr,
	snapshotPtr C.envoy_dynamic_module_type_stat_sink_snapshot_envoy_ptr,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_stat_sink_flush")
	wrapper := statSinkConfigManager.unwrap(unsafe.Pointer(configPtr))
	if wrapper == nil {
		return
	}
	snapshot := &dymMetricSnapshot{snapshotPtr: snapshotPtr}
	wrapper.sink.OnFlush(snapshot)
}

//export envoy_dynamic_module_on_stat_sink_on_histogram_complete
func envoy_dynamic_module_on_stat_sink_on_histogram_complete(
	configPtr C.envoy_dynamic_module_type_stat_sink_config_module_ptr,
	histogramName C.envoy_dynamic_module_type_envoy_buffer,
	value C.uint64_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_stat_sink_on_histogram_complete")
	wrapper := statSinkConfigManager.unwrap(unsafe.Pointer(configPtr))
	if wrapper == nil {
		return
	}
	wrapper.sink.OnHistogramComplete(envoyBufferToUnsafeEnvoyBuffer(histogramName), uint64(value))
}

//export envoy_dynamic_module_on_stat_sink_config_scheduled
func envoy_dynamic_module_on_stat_sink_config_scheduled(
	_ C.envoy_dynamic_module_type_stat_sink_config_envoy_ptr,
	configPtr C.envoy_dynamic_module_type_stat_sink_config_module_ptr,
	taskID C.uint64_t,
) {
	defer recovery.ExportVoid("envoy_dynamic_module_on_stat_sink_config_scheduled")
	wrapper := statSinkConfigManager.unwrap(unsafe.Pointer(configPtr))
	if wrapper == nil || wrapper.handle == nil || wrapper.handle.scheduler == nil {
		return
	}
	wrapper.handle.scheduler.onScheduled(uint64(taskID))
}
