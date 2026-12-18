# Is the Haiku checkout the one this tree pins? The pin is the superproject's gitlink for the
# submodule named by SUBMODULE= in ../haiku-src.lock, and ../haiku-src.lock's own COMMIT= only
# while that submodule does not exist yet.
#
# Warns, never fails. See the lock file for why: the checkout is actively developed by the same
# author, so a hard error would block that work, and the hazard here is a silent difference
# rather than a dangerous one. A warning that names both commits is what a reader needs.
function(aurora_check_haiku_src src lock)
	if(NOT EXISTS "${lock}")
		if(NOT EXISTS "${src}")
			message(WARNING "HAIKU_SRC does not exist: ${src}\n"
				"  The Interface Kit is compiled in place from it. Pass -DHAIKU_SRC=/path/to/Vitruvian "
				"or set the HAIKU_SRC environment variable.")
		endif()
		return()
	endif()
	file(STRINGS "${lock}" lines REGEX "^(COMMIT|BRANCH|PATHS|SUBMODULE)=")
	foreach(l ${lines})
		if(l MATCHES "^COMMIT=(.*)$")
			set(want "${CMAKE_MATCH_1}")
		elseif(l MATCHES "^BRANCH=(.*)$")
			set(wantBranch "${CMAKE_MATCH_1}")
		elseif(l MATCHES "^PATHS=(.*)$")
			string(REPLACE " " ";" paths "${CMAKE_MATCH_1}")
		elseif(l MATCHES "^SUBMODULE=(.*)$")
			set(submodule "${CMAKE_MATCH_1}")
		endif()
	endforeach()

	if(NOT EXISTS "${src}")
		set(hint "")
		if(submodule)
			set(hint "  The default is the pinned submodule. From the repository root run:\n    git submodule update --init ${submodule}\n")
		endif()
		message(WARNING "HAIKU_SRC does not exist: ${src}\n"
			"  The Interface Kit is compiled in place from it.\n"
			${hint}
			"  Or point the build at a checkout of your own with -DHAIKU_SRC=/path/to/Vitruvian "
			"or the HAIKU_SRC environment variable.")
		return()
	endif()

	find_package(Git QUIET)

	# One pin, not two. When the checkout is present as a submodule, the superproject's gitlink for
	# SUBMODULE= is the pin: git records it, git checks it out, and it cannot drift from what a
	# fresh clone gets. The lock's COMMIT= is then the same fact restated in a file nothing
	# enforces, so the gitlink wins and COMMIT= is meant to be deleted. Both are read while the
	# submodule is still being introduced, and a disagreement names which one is stale rather than
	# picking silently.
	set(pinFrom "kits/haiku-src.lock")
	if(GIT_FOUND AND submodule)
		execute_process(COMMAND ${GIT_EXECUTABLE} -C "${CMAKE_CURRENT_LIST_DIR}" ls-files -s -- ":/${submodule}"
			OUTPUT_VARIABLE gitlink OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
		if(gitlink MATCHES "^160000 ([0-9a-f]+)")
			set(pinned "${CMAKE_MATCH_1}")
			if(want AND NOT want STREQUAL pinned)
				message(WARNING
					"haiku-src: two pins disagree, so one of them is stale.\n"
					"  submodule ${submodule} (git, authoritative): ${pinned}\n"
					"  kits/haiku-src.lock COMMIT=:               ${want}\n"
					"  The submodule's recorded commit is what a fresh clone checks out, so it is the\n"
					"  pin. Delete COMMIT= from kits/haiku-src.lock, or bump the submodule, whichever\n"
					"  matches the commit that was actually tested.")
			endif()
			set(want "${pinned}")
			set(pinFrom "the ${submodule} submodule")
		endif()
	endif()
	if(NOT want)
		return()
	endif()
	if(NOT GIT_FOUND OR NOT IS_DIRECTORY "${src}/.git")
		message(STATUS "haiku-src: ${src} is not a git checkout; the pin from ${pinFrom} cannot be verified")
		return()
	endif()

	execute_process(COMMAND ${GIT_EXECUTABLE} -C "${src}" rev-parse HEAD
		OUTPUT_VARIABLE got OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
	execute_process(COMMAND ${GIT_EXECUTABLE} -C "${src}" rev-parse --abbrev-ref HEAD
		OUTPUT_VARIABLE gotBranch OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)

	if(NOT got STREQUAL want)
		message(WARNING
			"haiku-src: the Haiku checkout is NOT the pinned commit.\n"
			"  pinned:  ${want} (${wantBranch}, from ${pinFrom})\n"
			"  present: ${got} (${gotBranch})\n"
			"  Aurora compiles the Interface Kit from this tree in place, so the build differs from the\n"
			"  recorded one. Either check out the pin, or move the pin (${pinFrom}) and re-run\n"
			"  kits ctest plus demos/interface-kit and demos/kitchen-sink.")
	else()
		message(STATUS "haiku-src: ${got} (${gotBranch}), matches the pin from ${pinFrom}")
	endif()

	# Only the subtrees we compile. The checkout normally holds CMake build output at its top
	# level; warning about that would be noise, and noise next to a real warning is how a real
	# warning gets ignored.
	execute_process(COMMAND ${GIT_EXECUTABLE} -C "${src}" status --porcelain -- ${paths}
		OUTPUT_VARIABLE dirty OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
	if(NOT dirty STREQUAL "")
		message(WARNING
			"haiku-src: the compiled subtrees have uncommitted changes, so the commit pin does not\n"
			"  describe what is built:\n${dirty}")
	endif()
endfunction()
