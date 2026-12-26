# Corrupt files must make HDF5 report an error, not loop forever or crash.  A
# loop inside HDF5 cannot be interrupted from R, so each case runs in a child R
# process, which is stopped if it does not finish in time.
local({

  tmp_dir <- normalizePath(tempfile("hdf5lib_corrupt_"), winslash = "/", mustWork = FALSE)
  dir.create(tmp_dir)
  file.copy("corrupt_test.c", file.path(tmp_dir, "corrupt_test.c"))
  file.copy("Makevars",       file.path(tmp_dir, "Makevars"))
  old_wd <- setwd(tmp_dir)

  old_r_tests <- Sys.getenv("R_TESTS")
  Sys.setenv(R_TESTS = "")

  on.exit({
    setwd(old_wd)
    Sys.setenv(R_TESTS = old_r_tests)
  }, add = TRUE)

  compile_cmd <- paste(shQuote(file.path(R.home("bin"), "R")), 'CMD SHLIB corrupt_test.c')
  if (system(compile_cmd) != 0)
    stop("R CMD SHLIB failed to compile corrupt_test.c")

  so_file <- file.path(tmp_dir, paste0("corrupt_test", .Platform$dynlib.ext))
  rscript <- file.path(R.home("bin"), if (.Platform$OS.type == "windows") "Rscript.exe" else "Rscript")

  writeLines(c(
    sprintf("dyn.load(%s)", deparse(so_file)),
    "which <- as.integer(commandArgs(TRUE))",
    "repeat {",
    "  name <- .Call('C_corrupt_test', which)",
    "  if (is.null(name)) break",
    "  cat('ok -', name, '\\n')",
    "  which <- which + 1L",
    "}",
    "cat('finished\\n')"),
    "child.R")

  log_file <- file.path(tmp_dir, "child.log")
  status   <- system2(rscript, c("--vanilla", "child.R", "0"),
                      stdout = log_file, stderr = log_file, timeout = 120)
  log      <- readLines(log_file, warn = FALSE)
  cat(log, sep = "\n")

  if (status != 0 || !any(log == "finished"))
    stop("HDF5 mishandled a corrupt file (exit status ", status, "), in the case after:\n",
         paste(log, collapse = "\n"))
})
