/*
 * Reports what the OpenSSL this program loads offers, for the FIPS tests: whether
 * its default properties ask for FIPS, whether the FIPS provider is available,
 * and whether it serves SHA-256 and MD5. Built in the package build container
 * and run in the test container, which has no compiler and keeps its own
 * OpenSSL: installing the openssl command line tool would upgrade it.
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
