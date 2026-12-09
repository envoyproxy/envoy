#include <jni.h>

#include <iostream>
#include <thread>

#include "library/jni/jni_helper.h"

// NOLINT(namespace-envoy)

// This file contains JNI implementation used by
// `test/java/io/envoyproxy/envoymobile/jni/JniHelperTest.java` unit tests.

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void* /* reserved */) {
  Envoy::JNI::JniHelper::initialize(vm);
  Envoy::JNI::JniHelper::addToCache("java/lang/Exception", /* methods= */ {},
                                    /* static_methods= */ {}, /* fields= */ {},
                                    /* static_fields= */ {});
  Envoy::JNI::JniHelper::addToCache("java/lang/RuntimeException", /* methods= */ {},
                                    /* static_methods= */ {}, /* fields= */ {},
                                    /* static_fields= */ {});
  Envoy::JNI::JniHelper::addToCache(
      "io/envoyproxy/envoymobile/jni/JniHelperTest$Foo", /* methods= */
      {
          {"<init>", "()V"},
      },
      /* static_methods= */
      {
          {"staticMethod", "()V"},
      },
      /* fields= */
      {
          {"field", "I"},
      },
      /* static_fields= */
      {
          {"staticField", "I"},
      });
  return Envoy::JNI::JniHelper::getVersion();
}

extern "C" JNIEXPORT void JNICALL JNI_OnUnload(JavaVM*, void* /* reserved */) {
  Envoy::JNI::JniHelper::finalize();
}

extern "C" JNIEXPORT void JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getFieldId(
    JNIEnv* env, jclass, jclass clazz, jstring name, jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jni_helper.getFieldId(clazz, name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getFieldIdFromCache(JNIEnv* env, jclass,
                                                                     jstring class_name,
                                                                     jstring field_name,
                                                                     jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr class_name_ptr = jni_helper.getStringUtfChars(class_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr field_name_ptr = jni_helper.getStringUtfChars(field_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  auto clazz = jni_helper.findClassFromCache(class_name_ptr.get());
  jni_helper.getFieldIdFromCache(clazz, field_name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT void JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getStaticFieldId(
    JNIEnv* env, jclass, jclass clazz, jstring name, jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jni_helper.getStaticFieldId(clazz, name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getStaticFieldIdFromCache(JNIEnv* env, jclass,
                                                                           jstring class_name,
                                                                           jstring field_name,
                                                                           jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr class_name_ptr = jni_helper.getStringUtfChars(class_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr field_name_ptr = jni_helper.getStringUtfChars(field_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  auto clazz = jni_helper.findClassFromCache(class_name_ptr.get());
  jni_helper.getStaticFieldIdFromCache(clazz, field_name_ptr.get(), sig_ptr.get());
}

#define DEFINE_JNI_GET_FIELD(JAVA_TYPE, JNI_TYPE)                                                  \
  extern "C" JNIEXPORT JNI_TYPE JNICALL                                                            \
  Java_io_envoyproxy_envoymobile_jni_JniHelperTest_get##JAVA_TYPE##Field(                          \
      JNIEnv* env, jclass, jclass clazz, jobject object, jstring name, jstring signature) {        \
    Envoy::JNI::JniHelper jni_helper(env);                                                         \
    Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);         \
    Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);     \
    jfieldID field_id = jni_helper.getFieldId(clazz, name_ptr.get(), sig_ptr.get());               \
    return jni_helper.get##JAVA_TYPE##Field(object, field_id);                                     \
  }

DEFINE_JNI_GET_FIELD(Byte, jbyte)
DEFINE_JNI_GET_FIELD(Char, jchar)
DEFINE_JNI_GET_FIELD(Short, jshort)
DEFINE_JNI_GET_FIELD(Int, jint)
DEFINE_JNI_GET_FIELD(Long, jlong)
DEFINE_JNI_GET_FIELD(Float, jfloat)
DEFINE_JNI_GET_FIELD(Double, jdouble)
DEFINE_JNI_GET_FIELD(Boolean, jboolean)

extern "C" JNIEXPORT jobject JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getObjectField(JNIEnv* env, jclass, jclass clazz,
                                                                jobject object, jstring name,
                                                                jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jfieldID field_id = jni_helper.getFieldId(clazz, name_ptr.get(), sig_ptr.get());
  return jni_helper.getObjectField(object, field_id).release();
}

extern "C" JNIEXPORT void JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getMethodId(
    JNIEnv* env, jclass, jclass clazz, jstring name, jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jni_helper.getMethodId(clazz, name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getMethodIdFromCache(JNIEnv* env, jclass,
                                                                      jstring class_name,
                                                                      jstring method_name,
                                                                      jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr class_name_ptr = jni_helper.getStringUtfChars(class_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr method_name_ptr =
      jni_helper.getStringUtfChars(method_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  auto clazz = jni_helper.findClassFromCache(class_name_ptr.get());
  jni_helper.getMethodIdFromCache(clazz, method_name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getStaticMethodId(JNIEnv* env, jclass,
                                                                   jclass clazz, jstring name,
                                                                   jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jni_helper.getStaticMethodId(clazz, name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getStaticMethodIdFromCache(JNIEnv* env, jclass,
                                                                            jstring class_name,
                                                                            jstring method_name,
                                                                            jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr class_name_ptr = jni_helper.getStringUtfChars(class_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr method_name_ptr =
      jni_helper.getStringUtfChars(method_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  auto clazz = jni_helper.findClassFromCache(class_name_ptr.get());
  jni_helper.getStaticMethodIdFromCache(clazz, method_name_ptr.get(), sig_ptr.get());
}

extern "C" JNIEXPORT jclass JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_findClassFromCache(JNIEnv* env, jclass,
                                                                    jstring class_name) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr class_name_ptr = jni_helper.getStringUtfChars(class_name, nullptr);
  return jni_helper.findClassFromCache(class_name_ptr.get());
}

extern "C" JNIEXPORT jclass JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getObjectClass(
    JNIEnv* env, jclass, jobject object) {
  Envoy::JNI::JniHelper jni_helper(env);
  return jni_helper.getObjectClass(object).release();
}

extern "C" JNIEXPORT void JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_throwNew(
    JNIEnv* env, jclass, jstring class_name, jstring message) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr class_name_ptr = jni_helper.getStringUtfChars(class_name, nullptr);
  Envoy::JNI::StringUtfUniquePtr message_ptr = jni_helper.getStringUtfChars(message, nullptr);
  jni_helper.throwNew(class_name_ptr.get(), message_ptr.get());
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_exceptionOccurred(JNIEnv* env, jclass,
                                                                   jclass clazz, jstring name,
                                                                   jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getStaticMethodId(clazz, name_ptr.get(), sig_ptr.get());
  jni_helper.callStaticVoidMethod(clazz, method_id);
  return jni_helper.exceptionOccurred() != nullptr;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_exceptionClear(JNIEnv* env, jclass, jclass clazz,
                                                                jstring name, jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getStaticMethodId(clazz, name_ptr.get(), sig_ptr.get());
  jni_helper.callStaticVoidMethod(clazz, method_id);
  if (jni_helper.exceptionOccurred() != nullptr) {
    jni_helper.exceptionCleared();
    return true;
  }
  return false;
}

extern "C" JNIEXPORT jobject JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_newObject(
    JNIEnv* env, jclass, jclass clazz, jstring name, jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getMethodId(clazz, name_ptr.get(), sig_ptr.get());
  return jni_helper.newObject(clazz, method_id).release();
}

extern "C" JNIEXPORT jint JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getArrayLength(JNIEnv* env, jclass, jarray array) {
  Envoy::JNI::JniHelper jni_helper(env);
  return jni_helper.getArrayLength(array);
}

#define DEFINE_JNI_NEW_ARRAY(JAVA_TYPE, JNI_TYPE)                                                  \
  extern "C" JNIEXPORT JNI_TYPE JNICALL                                                            \
  Java_io_envoyproxy_envoymobile_jni_JniHelperTest_new##JAVA_TYPE##Array(JNIEnv* env, jclass,      \
                                                                         jsize length) {           \
    Envoy::JNI::JniHelper jni_helper(env);                                                         \
    return jni_helper.new##JAVA_TYPE##Array(length).release();                                     \
  }

DEFINE_JNI_NEW_ARRAY(Byte, jbyteArray)
DEFINE_JNI_NEW_ARRAY(Char, jcharArray)
DEFINE_JNI_NEW_ARRAY(Short, jshortArray)
DEFINE_JNI_NEW_ARRAY(Int, jintArray)
DEFINE_JNI_NEW_ARRAY(Long, jlongArray)
DEFINE_JNI_NEW_ARRAY(Float, jfloatArray)
DEFINE_JNI_NEW_ARRAY(Double, jdoubleArray)
DEFINE_JNI_NEW_ARRAY(Boolean, jbooleanArray)

extern "C" JNIEXPORT jobjectArray JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_newObjectArray(JNIEnv* env, jclass, jsize length,
                                                                jclass element_class,
                                                                jobject initial_element) {
  Envoy::JNI::JniHelper jni_helper(env);
  return jni_helper.newObjectArray(length, element_class, initial_element).release();
}

#define DEFINE_JNI_GET_ARRAY_ELEMENTS(JAVA_TYPE, JNI_TYPE, VALUE)                                  \
  extern "C" JNIEXPORT JNI_TYPE JNICALL                                                            \
  Java_io_envoyproxy_envoymobile_jni_JniHelperTest_get##JAVA_TYPE##ArrayElements(                  \
      JNIEnv* env, jclass, JNI_TYPE array) {                                                       \
    Envoy::JNI::JniHelper jni_helper(env);                                                         \
    auto array_elements = jni_helper.get##JAVA_TYPE##ArrayElements(array, nullptr);                \
    jsize length = jni_helper.getArrayLength(array);                                               \
    for (size_t i = 0; i < length; i++) {                                                          \
      array_elements.get()[i] = VALUE;                                                             \
    }                                                                                              \
    return array;                                                                                  \
  }

DEFINE_JNI_GET_ARRAY_ELEMENTS(Byte, jbyteArray, 123)
DEFINE_JNI_GET_ARRAY_ELEMENTS(Char, jcharArray, 'a')
DEFINE_JNI_GET_ARRAY_ELEMENTS(Short, jshortArray, 123)
DEFINE_JNI_GET_ARRAY_ELEMENTS(Int, jintArray, 123)
DEFINE_JNI_GET_ARRAY_ELEMENTS(Long, jlongArray, 123)
DEFINE_JNI_GET_ARRAY_ELEMENTS(Float, jfloatArray, 3.14)
DEFINE_JNI_GET_ARRAY_ELEMENTS(Double, jdoubleArray, 3.14)
DEFINE_JNI_GET_ARRAY_ELEMENTS(Boolean, jbooleanArray, true)

extern "C" JNIEXPORT jobject JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_getObjectArrayElement(JNIEnv* env, jclass,
                                                                       jobjectArray array,
                                                                       jsize index) {
  Envoy::JNI::JniHelper jni_helper(env);
  return jni_helper.getObjectArrayElement(array, index).release();
}

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_setObjectArrayElement(JNIEnv* env, jclass,
                                                                       jobjectArray array,
                                                                       jsize index, jobject value) {
  Envoy::JNI::JniHelper jni_helper(env);
  jni_helper.setObjectArrayElement(array, index, value);
}

#define DEFINE_JNI_SET_ARRAY_REGION(JAVA_TYPE, JNI_TYPE)                                           \
  extern "C" JNIEXPORT void JNICALL                                                                \
  Java_io_envoyproxy_envoymobile_jni_JniHelperTest_set##JAVA_TYPE##ArrayRegion(                    \
      JNIEnv* env, jclass, JNI_TYPE array, jsize start, jsize length, JNI_TYPE buffer) {           \
    Envoy::JNI::JniHelper jni_helper(env);                                                         \
    auto c_buffer = jni_helper.get##JAVA_TYPE##ArrayElements(buffer, nullptr);                     \
    env->Set##JAVA_TYPE##ArrayRegion(array, start, length, c_buffer.get());                        \
  }

DEFINE_JNI_SET_ARRAY_REGION(Byte, jbyteArray)
DEFINE_JNI_SET_ARRAY_REGION(Char, jcharArray)
DEFINE_JNI_SET_ARRAY_REGION(Short, jshortArray)
DEFINE_JNI_SET_ARRAY_REGION(Int, jintArray)
DEFINE_JNI_SET_ARRAY_REGION(Long, jlongArray)
DEFINE_JNI_SET_ARRAY_REGION(Float, jfloatArray)
DEFINE_JNI_SET_ARRAY_REGION(Double, jdoubleArray)
DEFINE_JNI_SET_ARRAY_REGION(Boolean, jbooleanArray)

#define DEFINE_JNI_CALL_METHOD(JAVA_TYPE, JNI_TYPE)                                                \
  extern "C" JNIEXPORT JNI_TYPE JNICALL                                                            \
  Java_io_envoyproxy_envoymobile_jni_JniHelperTest_call##JAVA_TYPE##Method(                        \
      JNIEnv* env, jclass, jclass clazz, jobject object, jstring name, jstring signature) {        \
    Envoy::JNI::JniHelper jni_helper(env);                                                         \
    Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);         \
    Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);     \
    jmethodID method_id = jni_helper.getMethodId(clazz, name_ptr.get(), sig_ptr.get());            \
    return jni_helper.call##JAVA_TYPE##Method(object, method_id);                                  \
  }

DEFINE_JNI_CALL_METHOD(Byte, jbyte)
DEFINE_JNI_CALL_METHOD(Char, jchar)
DEFINE_JNI_CALL_METHOD(Short, jshort)
DEFINE_JNI_CALL_METHOD(Int, jint)
DEFINE_JNI_CALL_METHOD(Long, jlong)
DEFINE_JNI_CALL_METHOD(Float, jfloat)
DEFINE_JNI_CALL_METHOD(Double, jdouble)
DEFINE_JNI_CALL_METHOD(Boolean, jboolean)

extern "C" JNIEXPORT void JNICALL Java_io_envoyproxy_envoymobile_jni_JniHelperTest_callVoidMethod(
    JNIEnv* env, jclass, jclass clazz, jobject object, jstring name, jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getMethodId(clazz, name_ptr.get(), sig_ptr.get());
  jni_helper.callVoidMethod(object, method_id);
}

extern "C" JNIEXPORT jobject JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_callObjectMethod(JNIEnv* env, jclass, jclass clazz,
                                                                  jobject object, jstring name,
                                                                  jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getMethodId(clazz, name_ptr.get(), sig_ptr.get());
  return jni_helper.callObjectMethod(object, method_id).release();
}

#define DEFINE_JNI_CALL_STATIC_METHOD(JAVA_TYPE, JNI_TYPE)                                         \
  extern "C" JNIEXPORT JNI_TYPE JNICALL                                                            \
  Java_io_envoyproxy_envoymobile_jni_JniHelperTest_callStatic##JAVA_TYPE##Method(                  \
      JNIEnv* env, jclass, jclass clazz, jstring name, jstring signature) {                        \
    Envoy::JNI::JniHelper jni_helper(env);                                                         \
    Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);         \
    Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);     \
    jmethodID method_id = jni_helper.getStaticMethodId(clazz, name_ptr.get(), sig_ptr.get());      \
    return jni_helper.callStatic##JAVA_TYPE##Method(clazz, method_id);                             \
  }

DEFINE_JNI_CALL_STATIC_METHOD(Byte, jbyte)
DEFINE_JNI_CALL_STATIC_METHOD(Char, jchar)
DEFINE_JNI_CALL_STATIC_METHOD(Short, jshort)
DEFINE_JNI_CALL_STATIC_METHOD(Int, jint)
DEFINE_JNI_CALL_STATIC_METHOD(Long, jlong)
DEFINE_JNI_CALL_STATIC_METHOD(Float, jfloat)
DEFINE_JNI_CALL_STATIC_METHOD(Double, jdouble)
DEFINE_JNI_CALL_STATIC_METHOD(Boolean, jboolean)

extern "C" JNIEXPORT void JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_callStaticVoidMethod(JNIEnv* env, jclass,
                                                                      jclass clazz, jstring name,
                                                                      jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getStaticMethodId(clazz, name_ptr.get(), sig_ptr.get());
  jni_helper.callStaticVoidMethod(clazz, method_id);
}

extern "C" JNIEXPORT jobject JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_callStaticObjectMethod(JNIEnv* env, jclass,
                                                                        jclass clazz, jstring name,
                                                                        jstring signature) {
  Envoy::JNI::JniHelper jni_helper(env);
  Envoy::JNI::StringUtfUniquePtr name_ptr = jni_helper.getStringUtfChars(name, nullptr);
  Envoy::JNI::StringUtfUniquePtr sig_ptr = jni_helper.getStringUtfChars(signature, nullptr);
  jmethodID method_id = jni_helper.getStaticMethodId(clazz, name_ptr.get(), sig_ptr.get());
  return jni_helper.callStaticObjectMethod(clazz, method_id).release();
}

extern "C" JNIEXPORT jobject JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_newDirectByteBuffer(JNIEnv* env, jclass) {
  Envoy::JNI::JniHelper jni_helper(env);
  char* bytes = new char[3];
  bytes[0] = 1;
  bytes[1] = 2;
  bytes[2] = 3;
  return jni_helper.newDirectByteBuffer(reinterpret_cast<void*>(bytes), sizeof(char) * 3).release();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_envoyproxy_envoymobile_jni_JniHelperTest_detachCurrentThread(JNIEnv*, jclass) {
  bool detached = false;
  std::thread thread([&detached]() {
    JavaVM* java_vm = Envoy::JNI::JniHelper::getJavaVm();
    JNIEnv* env = nullptr;
    // A new native thread is not attached to the JVM.
    if (java_vm->GetEnv(reinterpret_cast<void**>(&env), Envoy::JNI::JniHelper::getVersion()) !=
        JNI_EDETACHED) {
      return;
    }
    // `getThreadLocalEnv` attaches the current thread.
    if (Envoy::JNI::JniHelper::getThreadLocalEnv() == nullptr ||
        java_vm->GetEnv(reinterpret_cast<void**>(&env), Envoy::JNI::JniHelper::getVersion()) !=
            JNI_OK) {
      return;
    }
    Envoy::JNI::JniHelper::detachCurrentThread();
    detached = java_vm->GetEnv(reinterpret_cast<void**>(&env),
                               Envoy::JNI::JniHelper::getVersion()) == JNI_EDETACHED;
  });
  thread.join();
  return detached ? JNI_TRUE : JNI_FALSE;
}
