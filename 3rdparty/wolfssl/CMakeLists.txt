if(USE_SYSTEM_WOLFSSL)
	message(STATUS "RPCS3: using shared wolfssl")
	pkg_check_modules(WolfSSL REQUIRED IMPORTED_TARGET wolfssl>=4.7.0)
	add_library(wolfssl INTERFACE)
	target_link_libraries(wolfssl INTERFACE PkgConfig::WolfSSL)
else()
	set(WOLFSSL_TLS13 ON CACHE INTERNAL "" FORCE)
	set(WOLFSSL_SHA3 ON CACHE INTERNAL "")
	set(WOLFSSL_SHAKE256 ON CACHE INTERNAL "")
	set(WOLFSSL_BASE64_ENCODE OFF CACHE INTERNAL "")
	set(WOLFSSL_DES3 ON CACHE INTERNAL "")
	set(WOLFSSL_PWDBASED ON CACHE INTERNAL "")
	set(WOLFSSL_FAST_MATH ON CACHE INTERNAL "")
	set(WOLFSSL_EXAMPLES OFF CACHE INTERNAL "")
	set(WOLFSSL_CRYPT_TESTS OFF CACHE INTERNAL "")
	set(WOLFSSL_ASYNC_THREADS OFF CACHE INTERNAL "")
	set(WOLFSSL_BUILD_OUT_OF_TREE ON CACHE INTERNAL "")
	set(WOLFSSL_SNI ON CACHE INTERNAL "")
	set(WOLFSSL_OPENSSLEXTRA ON CACHE INTERNAL "")
	set(WOLFSSL_ALT_CERT_CHAINS ON CACHE INTERNAL "")

	add_subdirectory(wolfssl EXCLUDE_FROM_ALL)

	target_compile_definitions(wolfssl PUBLIC WOLFSSL_DES_ECB HAVE_WRITE_DUP FP_MAX_BITS=8192)
	target_compile_definitions(wolfssl INTERFACE WOLFSSL_USE_OPTIONS_H)

	if(RPCS3_PLATFORM_PS5)
		# RPCS3-PS5 (m47, game updates): Sony's update server (a0.ww.np.dl.playstation.net) sends its root, SCEI DNAS Root 05,
		# along with its certificate, and that root's serial number is 0. wolfSSL 5.9 accepts a serial-0 root only when it is
		# loaded as a trust anchor and rejects it inside a server's chain ("ASN parsing error, invalid input (-140)"), so every
		# update check failed. This lets such a certificate be parsed; the chain is still verified against the trusted root
		# (rpcs3/ps5/platform/ps5_updates.cpp) as before.
		target_compile_definitions(wolfssl PRIVATE WOLFSSL_ASN_ALLOW_0_SERIAL)
	endif()

	if(RPCS3_PLATFORM_PS5 AND NOT RPCS3_PS5_HOST)
		# RPCS3-PS5 (m38, RPCN's TLS): wolfSSL's generator is seeded from the CPU's RDSEED/RDRAND
		# (rpcs3/ps5/platform/libc/ps5_entropy.cpp, in the platform library the title links), not /dev/urandom.
		target_compile_definitions(wolfssl PRIVATE CUSTOM_RAND_GENERATE_SEED=rpcs3_ps5_wolfssl_seed)
		target_compile_options(wolfssl PRIVATE -include ${CMAKE_SOURCE_DIR}/rpcs3/ps5/platform/libc/ps5_entropy.h)
	endif()
endif()
