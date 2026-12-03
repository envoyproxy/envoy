Fixed the Rust SDK's destroy hooks reading through a raw pointer after a ``Box`` took ownership of it,
which Miri's Stacked Borrows model rejects.
