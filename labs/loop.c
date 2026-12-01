#include <stdio.h>
#include <unistd.h>

int main(void)
{
	while(1)
	{
		printf("running...\n");
		fflush(stdout);
		sleep(1);
	}
	return 0;
}
