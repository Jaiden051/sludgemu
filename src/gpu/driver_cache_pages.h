// The display driver's shader cache files, kept out of this process's working set.
//
// NVIDIA's driver maps its whole cache file (gigabytes, once a title's programs are in it) into every
// process that makes pipelines, and reads all of it when it opens the file. It looks up single entries
// afterwards, but the pages stay in the working set, as if the process needed them, and push out memory
// that is needed on machines with 16 GB. They are given back to the system's file cache here: what is
// looked up again comes back page by page.
//
// The driver reads the first file inside the call that creates the device, each page once: pages are given
// back while it reads, so the whole file is never in the working set.

#pragma once

// Looks for such mappings: closely for half a minute, then now and then for as long as the process lives
// (the driver opens a second file at the first pipeline no cache holds, whenever that is). Called before
// each device is created.
void driver_cache_pages_start();
