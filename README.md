
Description
===========

flock but with abstract Unix sockets.


Requirements
============

* Linux


Build
=====

```
gcc -O2 -o slock slock.c
```


Usage
=====

```
$ slock
Usage: slock [OPTIONS] NAME [COMMAND [ARG...]]
       slock [OPTIONS] -c COMMAND NAME

Acquire an exclusive abstract Unix socket lock.
If COMMAND is omitted, remain alive until terminated or until parent 
thread terminates.

Options:
  -n, --nonblock              Fail immediately if locked
  -w, --wait SECONDS          Wait up to SECONDS for lock
  -E, --conflict-exit-code N  Exit status on conflict
  -c, --command COMMAND       Execute COMMAND using the shell
  -h, --help                  Display this help

Lock names must contain 1 to 107 bytes.
```
