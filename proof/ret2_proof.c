/* CBMC harness for ret2.c. Hashing is proved separately in sha256_proof.c.
 * unwind: 5 */
#include <assert.h>

#include "ret2.h"
#include "../sha256.c"

int
main(void)
{
	ret2_event event;
	ret2 *copy = NULL;
	ret2 *r = ret2_new();
	int status;

	if (r == NULL)
		return 0;
	status = ret2_input(r, 1, NULL, NULL, 0);
	assert(status == RET2_OK || status == RET2_ENOMEM);
	if (status == RET2_OK)
		assert(ret2_put(r, 0, 1, NULL, 0) == RET2_ESRC);
	ret2_free(r);

	r = ret2_new();
	if (r == NULL)
		return 0;
	status = ret2_put(r, 2, 9, "b", 1);
	assert(status == RET2_OK || status == RET2_ENOMEM);
	ret2_free(r);

	r = ret2_new();
	if (r == NULL)
		return 0;
	assert(ret2_next(r, &event) == RET2_END);
	assert(ret2_input(r, 2, NULL, NULL, 0) == RET2_ESTATE);
	status = ret2_fork(r, &copy);
	assert(status == RET2_OK || status == RET2_ENOMEM);
	if (status == RET2_OK)
		assert(copy != NULL);
	ret2_free(copy);
	ret2_free(r);
	return 0;
}
