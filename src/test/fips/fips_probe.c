// Copyright 2026 Aerospike
// SPDX-License-Identifier: Apache-2.0

/*
 * For the FIPS tests, reports whether the OpenSSL this program loads asks for
 * FIPS by default, whether its FIPS provider is available, and whether it
 * serves SHA-256 and MD5.
 *
 * The test container has no compiler, so the probe is built in the package
 * build container. It keeps its own OpenSSL, since installing the openssl
 * command line tool would upgrade it.
 */

#include <stdio.h>

#include <openssl/evp.h>
#include <openssl/provider.h>

int
main(void)
{
	EVP_MD* sha256 = EVP_MD_fetch(NULL, "SHA256", NULL);
	EVP_MD* md5 = EVP_MD_fetch(NULL, "MD5", NULL);

	printf("fips=%d fips_provider=%s sha256=%s md5=%s\n",
			EVP_default_properties_is_fips_enabled(NULL),
			OSSL_PROVIDER_available(NULL, "fips") ? "yes" : "no",
			sha256 != NULL ? "yes" : "no", md5 != NULL ? "yes" : "no");

	EVP_MD_free(sha256);
	EVP_MD_free(md5);
	return 0;
}
