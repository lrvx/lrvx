# Frequently asked questions

## What is lrvx?

lrvx is a framework for building trading systems. It provides the core
runtime, venue connectors, language bindings and documentation needed to
build, test and run automated trading applications.

## Which languages can I use?

The core is written in C++, and the repository includes bindings and
support for other languages, including Python and Node.js. Check the
`bindings/` documentation and the folder for your language to see what is
available in your checkout.

## How do I build it?

Start with the build guides under `docs/build/` for your platform. The
project uses CMake, so a typical build configures a build directory first
and then compiles. If configuration fails, check that your compiler and
CMake versions meet the documented requirements before changing options.

## Can I test without a live venue account?

Yes. Use the demo, examples and test tooling before connecting to a live
venue. Never test a new strategy or connector with real funds or real API
keys until it has behaved correctly in a safe environment.

## Where do venue specific details live?

Venue documentation lives under `docs/venue/`, and connector code lives
under `connectors/` and `venue/`. Check those folders for the venue you
are integrating, including its authentication and rate limit notes.

## How do I report a problem?

Open an issue with your platform, compiler and CMake versions, the build
or run command you used, and the full error output. For connector
problems, name the venue and say whether you used a test or live
environment. Remove API keys, account identifiers and other secrets
before posting. See the support guide in the repository root for more
detail.
