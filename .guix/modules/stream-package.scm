;;; Guix package for stream.
;;;
;;; This directory is also a Guix channel (see .guix-channel), so the package
;;; is built from the same commit as the channel.  From a checkout:
;;;   guix build -f guix.scm
;;;
;;; SPDX-License-Identifier: GPL-3.0-or-later

(define-module (stream-package)
  #:use-module (gnu packages pkg-config)
  #:use-module (gnu packages vulkan)
  #:use-module (gnu packages xorg)
  #:use-module (guix build-system gnu)
  #:use-module (guix gexp)
  #:use-module (guix git-download)
  #:use-module ((guix licenses) #:prefix license:)
  #:use-module (guix packages)
  #:use-module (guix utils))

(define vcs-file?
  ;; Only files tracked by git; everything when this is not a git checkout.
  (or (git-predicate (string-append (current-source-directory) "/../.."))
      (const #t)))

(define-public stream
  (package
    (name "stream")
    (version "0.0-git")
    (source (local-file "../.." "stream-checkout"
                        #:recursive? #t
                        #:select? vcs-file?))
    (build-system gnu-build-system)
    (arguments
     (list
      #:tests? #f                       ;the test suite is in glasses
      #:make-flags #~(list (string-append "CC=" #$(cc-for-target))
                           (string-append "PREFIX=" #$output))
      #:phases #~(modify-phases %standard-phases
                   (delete 'configure))))
    (native-inputs (list pkg-config))
    (inputs (list libxcb vulkan-headers vulkan-loader xcb-util-renderutil))
    (home-page "https://github.com/imasou/stream")
    (synopsis "Lightweight compositor for X11")
    (description
     "stream is a compositor for X11 that works with any window manager.  It
sleeps until something changes and repaints only the damaged region.  It
renders with Vulkan or XRender, synchronises to vertical blank by default, and
shows fullscreen windows without compositing them.")
    (license license:gpl3+)))

stream
