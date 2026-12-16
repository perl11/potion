---
layout: default
title: Download Potion
---
Get the source from [github.com/perl11/potion](https://github.com/perl11/potion):

    $ git clone --recursive https://github.com/perl11/potion.git
    $ cd potion
    $ make

You get `bin/potion`. To test it, run:

    $ make test

and run a script with

    $ bin/potion script.pn

`make install` installs it (`PREFIX=/usr/local` by default). Report problems
[here](https://github.com/perl11/potion/issues).
