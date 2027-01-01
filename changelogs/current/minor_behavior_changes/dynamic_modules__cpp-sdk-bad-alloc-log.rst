The dynamic modules C++ SDK now logs only the first, second, fourth and each later power of two
``std::bad_alloc`` that the hooks of a module catch, since a module at its memory limit can fail a
hook on every request. It still logs every other exception that a hook throws, a
``std::bad_array_new_length`` included.
