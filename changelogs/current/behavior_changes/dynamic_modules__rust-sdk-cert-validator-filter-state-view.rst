Changed the Rust SDK of the dynamic modules cert validator so that a filter state value cannot be read after the module's own setter
replaced it. ``EnvoyCertValidator::get_filter_state`` returns a view of a value that ``EnvoyCertValidator::set_filter_state`` frees
when it sets the same key, but both took ``&self``, so a module could hold the view across the setter and read freed memory.
``set_filter_state`` now takes ``&mut self``, and ``CertValidatorConfig::do_verify_cert_chain`` takes ``&mut EnvoyCertValidator``, so
a module that implements the trait changes that signature.
