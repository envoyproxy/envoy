#include <openssl/ssl.h>
#include <ossl.h>

#include <memory>

extern "C" int SSL_CTX_apply_conf_commands(SSL_CTX* ctx, const SSL_CONF_COMMAND* commands,
                                           size_t count, size_t* failed_index) {
  *failed_index = count;
  // One configuration context per SSL_CTX. Some commands defer work until finish.
  std::unique_ptr<ossl_SSL_CONF_CTX, ossl_SSL_CONF_CTX_free_t> conf(ossl.ossl_SSL_CONF_CTX_new(),
                                                                    ossl.ossl_SSL_CONF_CTX_free);
  if (!conf) {
    return 0;
  }

  const unsigned int flags = ossl_SSL_CONF_FLAG_FILE | ossl_SSL_CONF_FLAG_CLIENT |
                             ossl_SSL_CONF_FLAG_SERVER | ossl_SSL_CONF_FLAG_CERTIFICATE |
                             ossl_SSL_CONF_FLAG_SHOW_ERRORS;
  ossl.ossl_SSL_CONF_CTX_set_flags(conf.get(), flags);
  ossl.ossl_SSL_CONF_CTX_set_ssl_ctx(conf.get(), ctx);
  for (size_t i = 0; i < count; ++i) {
    if (ossl.ossl_SSL_CONF_cmd(conf.get(), commands[i].name, commands[i].value) <= 0) {
      *failed_index = i;
      return 0;
    }
  }
  return ossl.ossl_SSL_CONF_CTX_finish(conf.get());
}
