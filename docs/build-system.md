# Stellar-core build system

Stellar core is built with a mix of autotools and cargo. Understanding
both build systems is necessary, unfortunately.

## Overview

The general shape of the build is as follows:

 1. `autogen.sh` runs `git submodule update` then `make-mks` and `autoreconf`
 2. `make-mks` uses git to extract file lists into makefile fragments used later:
      - `src/src.mk`
      - `lib/medida.mk`
      - `lib/lib.mk`
 3. `autoreconf` runs `autoconf` and `automake`, which cause the following transformations:
      - `configure.ac` => `configure` (autoconf)
      - `Makefile.am` => `Makefile.in` (automake)
      - `src/Makefile.am` => `src/Makefile.in` (also automake)
      - `lib/Makefile.am` => `lib/Makefile.in` (also automake)
 4. the user can then run `./configure` and pass configuration args
 5. `configure` causes the following transformations:
      - `Makefile.in` => `Makefile`
      - `src/Makefile.in` => `src/Makefile`
      - `lib/Makefile.in` => `lib/Makefile`
      - `config.h.in` => `config.h`
      - recursively configuring all lib/... directories
 6. the user can then run `make`, which will:
    - directly build all the C/C++ files
    - recursively build all C/C++ files in various lib/... subdirectories
    - indirectly build src/rust/... by running `cargo` in one of several different ways
    - finally link the C/C++ objects and cargo-built `libstellar_core.a` file

## Annoynig details

The rest of this document is just annoying details about each of the aforementioned steps
that we've learned or built manually through slow and unpleasant experience.

### Two different cargo build modes

The `cargo` sub-build _mainly_ concerns transforming rust code into a
standard linkable .a file `librust_stellar_core.a`; unfortunately this
can happen two completely different ways, arising from the fact that
there are multiple versions of soroban (one per protocol) linked in to
`librust_stellar_core.a`:

  - The easy and risky/wrong way: `cargo` runs once, reads a single
    Cargo.lock file at the root and uses the versions found in that
    lockfile for all _transitive dependencies_ including all
    dependencies of all versions of soroban. This risks accidentally
    perturbing a transitive dependency that from one minor version to
    another: cargo will assume "there's no difference" among minor
    versions and so opt to unify them to a single newest version, even
    if there is in fact an observable difference that would cause
    soroban to diverge. We reserve this mode for "unified" builds such
    as the "fastdev" mode (that also compiles-out all sorobans except
    the most recent few, see below).

  - The hard and more-correct (for us) way: `cargo` runs _once per
    soroban_ and produces a separate `libsoroban_env_host.rlib`, each
    of which are then provided to an outer `cargo` build as explicit
    pre-built dependencies for it to use when compiling
    `librust_stellar_core.a`. This allows us to pin down the minor
    versions of transitive dependencies that occur in each soroban,
    but at the expense of a lot of miserable plumbing in
    `src/Makefile.am`.  We use this more-correct mode for all
    production builds we expose to real network traffic, to minimize
    divergence risk.

### "Fastdev", soroban bloat and LTO

Early in soroban's life we thought it would be possible to
conditionally branch on protocol numbers at runtime, like we do in the
rest of stellar-core, so that a single version of soroban could be
kept around that speaks multiple protocols faithfully.

In practice this did not work: we found that there were too many
places where a small innocuous change would cause _metering changes_
and this would risk divergence if we didn't put a runtime protocol
branch on it, and these protocol branches were multiplying to take up
far too much of the code of soroban.

So instead we keep multiple soroban versions, one per major protocol
version, to allow current versions of core to replay old versions of
the network.

This makes compilation get significantly slower as we add protocols,
specifically when LTO (link-time optimization) is enabled. The
slowdown is significant enough to impair development, so there is a
configuration mode called "fastdev" that omits
all-but-the-most-recent-two protocols (curr and next) from the build.

Configuring with `--enable-fastdev-unsafe-for-production` turns this
mode on.  Doing so will also switch from a production build separate
cargo-per-soroban build to a "unified" (see above).

For a slightly less-intense but still significant speedup, one can
also build with `RUST_PROFILE=ci`, which the CI workflow does. This
produces production-style builds but with LTO turned down slightly,
to "thin" mode. This builds much faster and only sacrifices a small
amount of runtime performance; in practice not enough to cause CI
tests to slow down too much while still improving CI _build time_.

### "Next" protocol

Configuring with `--enable-next-protocol-version-unsafe-for-production`
turns on a bunch of static ifdef-style (and in rust, cfg-style)
conditional compilation guards for work-in-progress protocols.

For example, while the network is on protocol 30, "next" is 31
until such time as we finalize the feature-set that makes up
protocol 31. This "next" mode is being phased out in favour of
specific protocol-feature flags, but at the time of writing it
is still present in the code.

### Support for out-of-tree builds

The build can be done (and is done in CI) "out of tree", meaning that you run
`autogen.sh` from inside the source tree but then `configure` and `make` from
a directory _outside_ the source tree, adjacent to it or nested within it or
whatever.

This has some advantages:

  - if you're using a CI caching system based on mounts (as we do on
    namespace), the build directory can be cached between builds.

  - if you mount the source tree through a container host mount, you can
    build much faster because object files and source files don't go
    through the host mount, instead writing to the container's local
    filesystem. outputs will also not collide with those outside the
    container, such as linux objects colliding with macos objects.

It is also annoying because all the scripts associated with the build have
to qualify paths with things like `$(top_builddir)/...`
