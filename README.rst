Sunstorm QEMU for Solaris/SPARC
===============================

Run Solaris on emulated SPARCstation 2, 4 and 20 workstations. This
fork is based on QEMU 11.1.4. Supply your own OpenBoot ROM for the
selected machine and your own Solaris media or prepared guest disks.

.. image:: local-dev/ss20-cde.png
   :alt: Solaris 7 CDE on a SPARCstation 20 with four CPUs online and the GX framebuffer

Choosing a workstation
----------------------

* **SS-2** — experimental sun4c, Solaris 2.5.1, serial or GX console.
  See the `SS-2 setup guide <local-dev/SS2.md>`_.
* **SS-4** — Solaris 7, TCX by default. See the
  `installation and boot scripts <local-dev/README.md>`_.
* **SS-20** — Solaris 7, four SuperSPARC, SuperSPARC-II or RT625 CPUs,
  512 MiB RAM and a 1152×900 GX console. See the `SS-20 setup guide
  <local-dev/README.md#sparcstation-20-mp>`_.

Choose one card with ``-vga``. The GX model is a revision 8 CG6.
Use ``-vga cg6`` for GX, ``-vga tcx`` on SS-4 for TCX, or
``-vga none`` for a serial-only setup. The machine ROM is selected
by ``-bios``. GX uses separate SS-2 and sun4m FCode images under
``pc-bios``. To supply another GX card ROM, use
``-global sbus-gx.romfile=/absolute/path/to/card.fc``.

Quick start
-----------

With QEMU's build dependencies installed, run from the source directory::

    mkdir build && cd build
    ../configure --target-list=sparc-softmmu --enable-sdl
    ninja qemu-system-sparc
    cd ..
    python3 local-dev/ss20.py --qemu ./build/qemu-system-sparc \
        --display sdl --snapshot /path/to/ss20.rom /path/to/ss20-disks

The default is SuperSPARC-II. Add ``--cpu TI-SuperSparc-40`` for the
later direct MBus SM40 or ``--cpu Ross-HyperSparc-RT625`` for HyperSPARC.
The SS-20 launcher expects OpenBoot 2.25 and prepared root, usr and
export qcow2 disks. It verifies the stock ROM and passes its path
directly to QEMU. SMP startup is experimental. OpenBoot may stall or
detect fewer than four CPUs. The example discards disk writes on exit.
CDE requires a guest configured to start Xsun on cgsix0.

See `Solaris platform changes <SOLARIS-PATCHES.md>`_ and
`verification and limitations <TESTING.md>`_.

===========
QEMU README
===========

QEMU is a generic and open source machine & userspace emulator and
virtualizer.

QEMU is capable of emulating a complete machine in software without any
need for hardware virtualization support. By using dynamic translation,
it achieves very good performance. QEMU can also integrate with the Xen
and KVM hypervisors to provide emulated hardware while allowing the
hypervisor to manage the CPU. With hypervisor support, QEMU can achieve
near native performance for CPUs. When QEMU emulates CPUs directly it is
capable of running operating systems made for one machine (e.g. an ARMv7
board) on a different machine (e.g. an x86_64 PC board).

QEMU is also capable of providing userspace API virtualization for Linux
and BSD kernel interfaces. This allows binaries compiled against one
architecture ABI (e.g. the Linux PPC64 ABI) to be run on a host using a
different architecture ABI (e.g. the Linux x86_64 ABI). This does not
involve any hardware emulation, simply CPU and syscall emulation.

QEMU aims to fit into a variety of use cases. It can be invoked directly
by users wishing to have full control over its behaviour and settings.
It also aims to facilitate integration into higher level management
layers, by providing a stable command line interface and monitor API.
It is commonly invoked indirectly via the libvirt library when using
open source applications such as oVirt, OpenStack and virt-manager.

QEMU as a whole is released under the GNU General Public License,
version 2. For full licensing details, consult the LICENSE file.


Documentation
=============

Documentation can be found hosted online at
`<https://www.qemu.org/documentation/>`_. The documentation for the
current development version that is available at
`<https://www.qemu.org/docs/master/>`_ is generated from the ``docs/``
folder in the source tree, and is built by `Sphinx
<https://www.sphinx-doc.org/en/master/>`_.


Building
========

QEMU is multi-platform software intended to be buildable on all modern
Linux platforms, OS-X, Win32 (via the Mingw64 toolchain) and a variety
of other UNIX targets. The simple steps to build QEMU are:


.. code-block:: shell

  mkdir build
  cd build
  ../configure
  make

Additional information can also be found online via the QEMU website:

* `<https://wiki.qemu.org/Hosts/Linux>`_
* `<https://wiki.qemu.org/Hosts/Mac>`_
* `<https://wiki.qemu.org/Hosts/W32>`_


Submitting patches
==================

The QEMU source code is maintained under the GIT version control system.

.. code-block:: shell

   git clone https://gitlab.com/qemu-project/qemu.git

When submitting patches, one common approach is to use 'git
format-patch' and/or 'git send-email' to format & send the mail to the
qemu-devel@nongnu.org mailing list. All patches submitted must contain
a 'Signed-off-by' line from the author. Patches should follow the
guidelines set out in the `style section
<https://www.qemu.org/docs/master/devel/style.html>`_ of
the Developers Guide.

Additional information on submitting patches can be found online via
the QEMU website:

* `<https://wiki.qemu.org/Contribute/SubmitAPatch>`_
* `<https://wiki.qemu.org/Contribute/TrivialPatches>`_

The QEMU website is also maintained under source control.

.. code-block:: shell

  git clone https://gitlab.com/qemu-project/qemu-web.git

* `<https://www.qemu.org/2017/02/04/the-new-qemu-website-is-up/>`_

A 'git-publish' utility was created to make above process less
cumbersome, and is highly recommended for making regular contributions,
or even just for sending consecutive patch series revisions. It also
requires a working 'git send-email' setup, and by default doesn't
automate everything, so you may want to go through the above steps
manually for once.

For installation instructions, please go to:

*  `<https://github.com/stefanha/git-publish>`_

The workflow with 'git-publish' is:

.. code-block:: shell

  $ git checkout master -b my-feature
  $ # work on new commits, add your 'Signed-off-by' lines to each
  $ git publish

Your patch series will be sent and tagged as my-feature-v1 if you need to refer
back to it in the future.

Sending v2:

.. code-block:: shell

  $ git checkout my-feature # same topic branch
  $ # making changes to the commits (using 'git rebase', for example)
  $ git publish

Your patch series will be sent with 'v2' tag in the subject and the git tip
will be tagged as my-feature-v2.

Bug reporting
=============

The QEMU project uses GitLab issues to track bugs. Bugs
found when running code built from QEMU git or upstream released sources
should be reported via:

* `<https://gitlab.com/qemu-project/qemu/-/issues>`_

If using QEMU via an operating system vendor pre-built binary package, it
is preferable to report bugs to the vendor's own bug tracker first. If
the bug is also known to affect latest upstream code, it can also be
reported via GitLab.

For additional information on bug reporting consult:

* `<https://wiki.qemu.org/Contribute/ReportABug>`_


ChangeLog
=========

For version history and release notes, please visit
`<https://wiki.qemu.org/ChangeLog/>`_ or look at the git history for
more detailed information.


Contact
=======

The QEMU community can be contacted in a number of ways, with the two
main methods being email and IRC:

* `<mailto:qemu-devel@nongnu.org>`_
* `<https://lists.nongnu.org/mailman/listinfo/qemu-devel>`_
* #qemu on irc.oftc.net

Information on additional methods of contacting the community can be
found online via the QEMU website:

* `<https://wiki.qemu.org/Contribute/StartHere>`_
