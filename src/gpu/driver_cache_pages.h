// The display driver's shader cache files, kept out of this process's working set.
//
// NVIDIA's driver maps its whole cache file (gigabytes, once a title's programs are in it) into every
// process that makes pipelines, and reads all of it when it opens the file. It looks up single entries
// afterwards, but the pages stay in the working set, as if the process needed them, and push out memory
// that is needed on machines with 16 GB. They are given back to the system's file cache here: what is
// looked up again comes back page by page.

#pragma once

// Starts looking for such mappings, now and then for as long as the process lives (the driver opens a
// second file at the first pipeline no cache holds, whenever that is).
void driver_cache_pages_start();
