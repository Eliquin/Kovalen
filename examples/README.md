# Examples to try on Kovalen

Two C programs for TinyCC (`tcc.kapp`, from Kovalen-apps: install it
first with `install tcc.kapp`) and two Lua scripts.

Lua scripts are data, so they run anywhere:

    run lua hello.lua
    run lua life.lua 30

C programs run only from a folder root has allowed (the execution
policy, docs/MUSL.md), so root compiles into one:

    sudo mkdir /disk/progs
    sudo security allow /disk/progs --removable    (--removable: a USB stick)
    sudo run tcc primes.c -o /disk/progs/primes
    run /disk/progs/primes 5000000
