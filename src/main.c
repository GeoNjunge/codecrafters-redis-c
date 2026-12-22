#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <poll.h>
#include <arpa/inet.h>
#include <assert.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stdbool.h>
#include <sys/time.h>

#define MAX_ENTRIES 1024

typedef struct
{
	char *key;
	char *val;
	int in_use;
	long long expires_at_ms;
} Entry;

typedef struct
{
	int client_fd;
	char *key;
	long long expires_at_ms;
	int active;
} BlockedClient;

BlockedClient blocked_lists[1024];

typedef struct
{
	char *key;
	char **items;
	int size;
	int capacity;
	int in_use;
} Stringlist;

Stringlist list(const char *key)
{
	Stringlist new_list = {
		.key = strdup(key),
		.items = NULL,
		.size = 0,
		.capacity = 0,
		.in_use = 1};
	return new_list;
}

Stringlist lists[MAX_ENTRIES];

int list_rpush(Stringlist *list, const char *item)
{
	if (list->size == list->capacity)
	{
		int new_cap = (list->capacity == 0) ? 4 : list->capacity * 2;
		list->items = realloc(list->items, new_cap * sizeof(char *));
		list->capacity = new_cap;
	}

	list->items[list->size] = strdup(item);
	list->size++;
	return list->size;
}

char *list_lpop(Stringlist *list)
{
	if (list->size == 0)
		return NULL;

	char *popped = list->items[0];
	if (list->size > 1)
	{
		memmove(&list->items[0],
				&list->items[1],
				(list->size - 1) * sizeof(char *));
	}
	list->size--;
	return popped; // Caller owns this heap pointer and must free(popped) after sending!
}

int list_lpush(Stringlist *list, const char *item)
{
	if (list->size == list->capacity)
	{
		int new_cap = (list->capacity == 0) ? 4 : list->capacity * 2;
		list->items = realloc(list->items, new_cap * sizeof(char *));
		list->capacity = new_cap;
	}

	memmove(&list->items[1], &list->items[0], list->size * sizeof(char *));
	list->items[0] = strdup(item);
	list->size++;
	return list->size;
}

long long current_time_ms()
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (long long)tv.tv_sec * 1000 + (tv.tv_usec / 1000);
}

long long get_earliest_expires_at_ms(void)
{
	long long earliest_expires_at = 0;

	for (int i = 0; i < MAX_ENTRIES; i++)
	{
		if (blocked_lists[i].active == 1 && blocked_lists[i].expires_at_ms > 0)
		{
			if (earliest_expires_at == 0 || blocked_lists[i].expires_at_ms < earliest_expires_at)
			{
				earliest_expires_at = blocked_lists[i].expires_at_ms;
			}
		}
	}

	return earliest_expires_at; // Returns 0 if no active finite timeouts exist
}

Entry store[MAX_ENTRIES];
void store_set(const char *key, const char *val, long long ttl_ms)
{
	for (int i = 0; i < MAX_ENTRIES; i++)
	{
		if (store[i].in_use == 1 && strcmp(store[i].key, key) == 0)
		{
			free(store[i].val);
			store[i].val = strdup(val);
			if (ttl_ms > 0)
			{
				store[i].expires_at_ms = current_time_ms() + ttl_ms;
			}
			else
			{
				store[i].expires_at_ms = 0;
			}
			return;
		}
	}

	for (int i = 0; i < MAX_ENTRIES; i++)
	{
		if (store[i].in_use == 0)
		{
			store[i].key = strdup(key);
			store[i].val = strdup(val);
			store[i].in_use = 1;
			if (ttl_ms > 0)
			{
				store[i].expires_at_ms = current_time_ms() + ttl_ms;
			}
			else
			{
				store[i].expires_at_ms = 0;
			}
			return;
		}
	}
}

const char *store_get(const char *key)
{
	for (int i = 0; i < MAX_ENTRIES; i++)
	{
		if (store[i].in_use == 1 && strcmp(store[i].key, key) == 0)
		{
			if (store[i].expires_at_ms > 0 && current_time_ms() >= store[i].expires_at_ms)
			{
				free(store[i].key);
				free(store[i].val);
				store[i].key = NULL;
				store[i].val = NULL;
				store[i].in_use = 0;
				store[i].expires_at_ms = 0;
				return NULL;
			}
			else
			{
				return store[i].val;
			}
		}
	}

	return NULL;
}

int parse_input(char *req_str, ssize_t read_bytes, char *req_arr[])
{
	int i = 1;
	int total_len = 0;

	while (req_str[i] >= '0' && req_str[i] <= '9')
	{
		total_len = total_len * 10 + (req_str[i] - '0');
		i++;
	}

	int item_idx = 0;

	while (item_idx < total_len)
	{
		int len = 0;

		i += 3;

		while (req_str[i] >= '0' && req_str[i] <= '9')
		{
			len = len * 10 + (req_str[i] - '0');
			i++;
		}

		i += 2;
		if (i + len >= read_bytes)
			return -1;

		req_arr[item_idx] = &req_str[i];
		i += len;
		req_str[i] = '\0';
		item_idx++;
	}
	return total_len;
}

int main()
{
	// Disable output buffering
	setbuf(stdout, NULL);
	setbuf(stderr, NULL);

	// You can use print statements as follows for debugging, they'll be visible when running tests.
	printf("Logs from your program will appear here!\n");

	// Uncomment the code below to pass the first stage
	//
	int server_fd;
	socklen_t client_addr_len;
	struct sockaddr_in client_addr;

	server_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (server_fd == -1)
	{
		printf("Socket creation failed: %s...\n", strerror(errno));
		return 1;
	}

	// Since the tester restarts your program quite often, setting SO_REUSEADDR
	// ensures that we don't run into 'Address already in use' errors
	int reuse = 1;
	if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0)
	{
		printf("SO_REUSEADDR failed: %s \n", strerror(errno));
		return 1;
	}

	struct sockaddr_in serv_addr = {
		.sin_family = AF_INET,
		.sin_port = htons(6379),
		.sin_addr = {htonl(INADDR_ANY)},
	};

	if (bind(server_fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) != 0)
	{
		printf("Bind failed: %s \n", strerror(errno));
		return 1;
	}

	int connection_backlog = 5;

	if (listen(server_fd, connection_backlog) != 0)
	{
		printf("Listen failed: %s \n", strerror(errno));
		return 1;
	}

	struct pollfd fds[MAX_ENTRIES];
	for (int i = 0; i < MAX_ENTRIES; i++)
	{
		fds[i].fd = -1;
	}
	int nfds = 1; // Start with the server socket
	fds[0].fd = server_fd;
	fds[0].events = POLLIN;

	while (1)
	{
		printf("Waiting for events...\n");
		long long earliest_expires_at = get_earliest_expires_at_ms(); // Returns 0 (or -1) if none active
		int timeout = -1;
		if (earliest_expires_at > 0)
		{
			long long diff = earliest_expires_at - current_time_ms();
			timeout = (diff > 0) ? (int)diff : 0;
		}

		int n = poll(fds, nfds, timeout);

		if (n == -1)
		{
			perror("Poll failed");
			break;
		}
		else
		{

			long long now = current_time_ms();
			for (int i = 0; i < MAX_ENTRIES; i++)
			{
				if (blocked_lists[i].active == 1 &&
					blocked_lists[i].expires_at_ms > 0 &&
					now >= blocked_lists[i].expires_at_ms)
				{

					const char *null_arr = "*-1\r\n";
					send(blocked_lists[i].client_fd, null_arr, strlen(null_arr), 0);

					free(blocked_lists[i].key);
					blocked_lists[i].key = NULL;
					blocked_lists[i].active = 0;
					blocked_lists[i].expires_at_ms = 0;
				}
			}
		}
		// Check if the server socket has a new connection
		if (fds[0].revents & POLLIN)
		{
			client_addr_len = sizeof(client_addr);
			int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_addr_len);

			if (client_fd == -1)
			{
				perror("Accept failed");
				continue;
			}

			printf("Client connected from %s:%d\n", inet_ntoa(client_addr.sin_addr), ntohs(client_addr.sin_port));

			// Append the new client file descriptor to the fds array
			if (nfds < MAX_ENTRIES)
			{
				fds[nfds].fd = client_fd;
				fds[nfds].events = POLLIN;
				fds[nfds].revents = 0;
				nfds++;
			}
			else
			{
				printf("Maximum number of clients reached, dropping connection.\n");
				close(client_fd);
			}
		}

		// Process data from existing clients
		for (int i = 1; i < nfds; i++)
		{
			if (fds[i].revents & POLLIN)
			{
				char buffer[1024];
				int client_fd = fds[i].fd;
				ssize_t read_bytes = recv(client_fd, buffer, sizeof(buffer), 0);
				if (read_bytes > 0)
				{

					char *req_arr[64];
					int num_args = parse_input(buffer, read_bytes, req_arr); // Parsing input && returning a RESP bulk string

					if (num_args > 0 && strcasecmp(req_arr[0], "ECHO") == 0)
					{
						char *arg = req_arr[1];
						char response[1024];
						int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(arg), arg);
						send(client_fd, response, res_len, 0);
					}
					else if (num_args >= 3 && strcasecmp(req_arr[0], "SET") == 0)
					{
						long long ttl_ms = 0;
						if (num_args >= 5)
						{
							long long raw_ttl = atoll(req_arr[4]);
							if (strcasecmp(req_arr[3], "PX") == 0)
							{
								ttl_ms = raw_ttl;
							}
							else if (strcasecmp(req_arr[3], "EX") == 0)
							{
								ttl_ms = raw_ttl * 1000;
							}
							else
							{
								ttl_ms = 0;
							}
						}

						store_set(req_arr[1], req_arr[2], ttl_ms);
						const char *message = "+OK\r\n";
						send(client_fd, message, strlen(message), 0);
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "GET") == 0)
					{
						const char *res = store_get(req_arr[1]);

						if (res)
						{
							char response[1024];
							int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(res), res);
							send(client_fd, response, res_len, 0);
						}
						else
						{
							const char *message = "$-1\r\n";

							send(client_fd, message, strlen(message), 0);
						}
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "RPUSH") == 0)
					{

						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES - 1; i++)
						{
							if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0)
							{
								target_idx = i;
								break;
							}
						}

						if (target_idx == -1)
						{
							for (int i = 0; i < MAX_ENTRIES - 1; i++)
							{
								if (lists[i].in_use == 0)
								{
									lists[i] = list(req_arr[1]);
									target_idx = i;
									break;
								}
							}
						}

						char response[1024];
						int new_size = 0;

						for (int i = 2; i < num_args; i++)
						{
							new_size = list_rpush(&lists[target_idx], req_arr[i]);
						}

						int res_len = snprintf(response, sizeof(response), ":%d\r\n", new_size);

						for (int i = 0; i < MAX_ENTRIES; i++)
						{

							if (blocked_lists[i].active == 1 && strcmp(blocked_lists[i].key, req_arr[1]) == 0)
							{
								char *popped = list_lpop(&lists[target_idx]);
								char blpop_response[1024];
								int blpop_res_len = snprintf(blpop_response, sizeof(blpop_response),
															 "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n",
															 strlen(req_arr[1]), req_arr[1],
															 strlen(popped), popped);
								send(blocked_lists[i].client_fd, blpop_response, blpop_res_len, 0);
								blocked_lists[i].active = 0;
								free(blocked_lists[i].key);
								break;
							}
						}

						send(client_fd, response, res_len, 0);
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "LPUSH") == 0)
					{

						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES - 1; i++)
						{
							if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0)
							{
								target_idx = i;
								break;
							}
						}

						if (target_idx == -1)
						{
							for (int i = 0; i < MAX_ENTRIES - 1; i++)
							{
								if (lists[i].in_use == 0)
								{
									lists[i] = list(req_arr[1]);
									target_idx = i;
									break;
								}
							}
						}

						char response[1024];
						int new_size = 0;
						for (int i = 2; i < num_args; i++)
						{
							new_size = list_lpush(&lists[target_idx], req_arr[i]);
						}
						int res_len = snprintf(response, sizeof(response), ":%d\r\n", new_size);

						for (int i = 0; i < MAX_ENTRIES; i++)
						{

							if (blocked_lists[i].active == 1 && strcmp(blocked_lists[i].key, req_arr[1]) == 0)
							{
								char *popped = list_lpop(&lists[target_idx]);
								char blpop_response[1024];
								int blpop_res_len = snprintf(blpop_response, sizeof(blpop_response),
															 "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n",
															 strlen(req_arr[1]), req_arr[1],
															 strlen(popped), popped);
								send(blocked_lists[i].client_fd, blpop_response, blpop_res_len, 0);
								blocked_lists[i].active = 0;
								free(blocked_lists[i].key);
								break;
							}
						}

						send(client_fd, response, res_len, 0);
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "LPOP") == 0)
					{

						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES - 1; i++)
						{
							if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0)
							{
								target_idx = i;
								break;
							}
						}

						if (target_idx == -1 || lists[target_idx].size == 0)
						{
							if (num_args == 2)
							{
								const char *message = "$-1\r\n";
								send(client_fd, message, strlen(message), 0);
							}
							else
							{
								const char *message = "*0\r\n";
								send(client_fd, message, strlen(message), 0);
							}
						}
						else
						{

							char response[1024];
							int offset = 0;
							int count = 0;

							if (num_args == 2)
							{
								char *popped = list_lpop(&lists[target_idx]);

								int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(popped), popped);
								send(client_fd, response, res_len, 0);
							}
							else if (num_args == 3)
							{
								count = atoi(req_arr[2]);

								if (count >= lists[target_idx].size)
								{
									count = lists[target_idx].size;
								}

								offset += snprintf(response + offset, sizeof(response) - offset, "*%d\r\n", count);

								for (int i = 0; i < count; i++)
								{
									char *popped = lists[target_idx].items[i];

									offset += snprintf(response + offset, sizeof(response) - offset, "$%zu\r\n%s\r\n", strlen(popped), popped);
									free(popped);
									lists[target_idx].items[i] = NULL;
								}

								memmove(&lists[target_idx].items[0],
										&lists[target_idx].items[count],
										(lists[target_idx].size - count) * sizeof(char *));

								lists[target_idx].size -= count;
								send(client_fd, response, offset, 0);
							}
						}
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "LINDEX") == 0)
					{
						// args - key
						// check if key is valid (exists and in use)
						// if negative convert to positive with list[target_idx]->size + value
						// return the value at that index
						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES - 1; i++)
						{
							if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0)
							{
								target_idx = i;
								break;
							}
						}

						if (target_idx == -1)
						{
							const char *message = "$-1\r\n";
							send(client_fd, message, strlen(message), 0);
						}
						else
						{
							int index = atoi(req_arr[2]);
							if (index < 0)
							{
								index = index + lists[target_idx].size;
							}

							if (index >= lists[target_idx].size || index < 0)
							{
								const char *message = "$-1\r\n";
								send(client_fd, message, strlen(message), 0);
							}

							char response[1024];
							char *val = lists[target_idx].items[index];
							int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(val), val);
							send(client_fd, response, res_len, 0);
						}
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "LLEN") == 0)
					{

						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES - 1; i++)
						{
							if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0)
							{
								target_idx = i;
								break;
							}
						}

						int size = 0;
						if (target_idx != -1)
						{
							size = lists[target_idx].size;
						}

						char response[1024];
						int res_len = snprintf(response, sizeof(response), ":%d\r\n", size);
						send(client_fd, response, res_len, 0);
					}
					else if (num_args >= 2 && strcasecmp(req_arr[0], "LRANGE") == 0)
					{
						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES; i++)
						{
							if (lists[i].in_use == 1 && (strcmp(lists[i].key, req_arr[1]) == 0))
							{
								target_idx = i;
								break;
							}
						}

						char response[1024];
						size_t offset = 0;

						if (target_idx == -1)
						{
							offset += (size_t)snprintf(response + offset, sizeof(response) - offset, "*0\r\n");
						}
						else
						{
							Stringlist target = lists[target_idx];
							int len = target.size;
							int start = atoi(req_arr[2]);
							int stop = atoi(req_arr[3]);

							// 1. Handle negative indices (e.g., -1 means the last element)
							if (start < 0)
								start = len + start;
							if (stop < 0)
								stop = len + stop;

							// 2. Clamp indices to valid array bounds
							if (start < 0)
								start = 0;
							if (stop >= len)
								stop = len - 1;

							if (len == 0 || start > stop || start >= len)
							{
								offset += snprintf(response + offset, sizeof(response) - offset, "*0\r\n");
							}
							else
							{
								int num_elements = stop - start + 1;
								offset += snprintf(response + offset, sizeof(response) - offset, "*%d\r\n", num_elements);

								for (int i = start; i <= stop; i++)
								{
									char *current_str = target.items[i];
									int written = snprintf(response + offset, sizeof(response) - offset, "$%zu\r\n%s\r\n", strlen(current_str), current_str);
									offset += (size_t)written;
								}
							}
						}

						send(client_fd, response, offset, 0);
					}
					else if (num_args >= 3 && strcasecmp(req_arr[0], "BLPOP") == 0)
					{
						char *key = req_arr[1];
						double timeout_sec = atof(req_arr[2]);

						// 1. Search if the list already exists
						int target_idx = -1;
						for (int i = 0; i < MAX_ENTRIES; i++)
						{
							if (lists[i].in_use == 1 && strcmp(lists[i].key, key) == 0)
							{
								target_idx = i;
								break;
							}
						}

						// 2. If list exists and has items, pop immediately and reply
						if (target_idx != -1 && lists[target_idx].size > 0)
						{
							char *popped = list_lpop(&lists[target_idx]);
							char response[1024];
							int res_len = snprintf(response, sizeof(response),
												   "*2\r\n$%zu\r\n%s\r\n$%zu\r\n%s\r\n",
												   strlen(key), key,
												   strlen(popped), popped);
							send(client_fd, response, res_len, 0);
							free(popped);
						}
						else
						{
							// 3. Otherwise, add this client to the first open slot in blocked_lists
							for (int i = 0; i < MAX_ENTRIES; i++)
							{
								if (blocked_lists[i].active == 0)
								{
									blocked_lists[i].client_fd = client_fd;
									blocked_lists[i].key = strdup(key);
									blocked_lists[i].expires_at_ms = (timeout_sec > 0)
																		 ? current_time_ms() + (long long)(timeout_sec * 1000)
																		 : 0;
									blocked_lists[i].active = 1;
									break;
								}
							}
						}
					}
					else
					{
						const char *message = "+PONG\r\n";

						send(client_fd, message, strlen(message), 0);
					}
				}
				else if (read_bytes == 0)
				{
					// Client disconnected
					close(fds[i].fd);
					fds[i].fd = -1;
					printf("Client %d disconnected.\n", i);
				}
				else
				{
					perror("Read from client failed");
					close(fds[i].fd);
					fds[i].fd = -1;
				}
			}
		}
	}

	close(server_fd);
	return 0;
}

// 	while (true) {
// 			client_addr_len = sizeof(client_addr);
// 			int client_fd = accept(server_fd, (struct sockaddr *) &client_addr, &client_addr_len);
// 			printf("Client connected\r\n");

// 			pid_t pid = fork();
// 			assert(pid != -1);
// 			if (pid == 0) {
// 				assert(close(server_fd) == 0);

// 				char buffer[1024];

// 				while (1) {
// 					ssize_t read_bytes = recv(client_fd, buffer, sizeof(buffer), 0);

// 					if (read_bytes <= 0) break;

// 				char *req_arr[64];
// 				int num_args = parse_input(buffer, read_bytes, req_arr); // Parsing input && returning a RESP bulk string

// 				if (num_args > 0 && strcasecmp(req_arr[0], "ECHO") == 0) {
// 					char *arg = req_arr[1];
// 					char response[1024];
// 					int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(arg), arg);
// 					send(client_fd, response, res_len, 0);

// 				} else if (num_args >= 3 && strcasecmp(req_arr[0], "SET") == 0) {
// 					long long ttl_ms = 0;
// 					if (num_args >= 5) {
// 						long long raw_ttl = atoll(req_arr[4]);
// 						if (strcasecmp(req_arr[3], "PX") == 0) {
// 							ttl_ms = raw_ttl;
// 						} else if (strcasecmp(req_arr[3], "EX") == 0) {
// 							ttl_ms = raw_ttl * 1000;
// 						} else {
// 							ttl_ms = 0;
// 						}
// 					}

// 					store_set(req_arr[1], req_arr[2], ttl_ms);
//                     const char *message = "+OK\r\n";
//                     send(client_fd, message, strlen(message), 0);

// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "GET") == 0) {
// 					const char *res = store_get(req_arr[1]);

// 					if (res) {
// 						char response[1024];
// 						int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(res), res);
// 						send(client_fd, response, res_len, 0);

// 					} else {
// 						const char *message = "$-1\r\n";

// 						send(client_fd, message, strlen(message), 0);
// 					}

// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "RPUSH") == 0) {

// 					int target_idx = -1;
// 					for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 						if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0) {
// 							target_idx = i;
// 							break;
// 						}
// 					}

// 					if (target_idx == -1) {
// 						for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 							if (lists[i].in_use == 0) {
// 								lists[i] = list(req_arr[1]);
// 								target_idx = i;
// 								break;
// 							}
// 						}
// 					}

// 					char response[1024];
// 					int new_size = 0;
// 					for (int i = 2; i < num_args; i++) {
// 						new_size = list_rpush(&lists[target_idx], req_arr[i]);
// 					}
// 					int res_len = snprintf(response, sizeof(response), ":%d\r\n", new_size);
//                     send(client_fd, response, res_len, 0);

// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "LPUSH") == 0) {

// 					int target_idx = -1;
// 					for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 						if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0) {
// 							target_idx = i;
// 							break;
// 						}
// 					}

// 					if (target_idx == -1) {
// 						for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 							if (lists[i].in_use == 0) {
// 								lists[i] = list(req_arr[1]);
// 								target_idx = i;
// 								break;
// 							}
// 						}
// 					}

// 					char response[1024];
// 					int new_size = 0;
// 					for (int i = 2; i < num_args; i++) {
// 						new_size = list_lpush(&lists[target_idx], req_arr[i]);
// 					}
// 					int res_len = snprintf(response, sizeof(response), ":%d\r\n", new_size);
//                     send(client_fd, response, res_len, 0);

// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "LPOP") == 0) {

// 					int target_idx = -1;
// 					for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 						if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0) {
// 							target_idx = i;
// 							break;
// 						}
// 					}

// 					if (target_idx == -1 || lists[target_idx].size == 0) {
// 						if (num_args == 2) {
// 							const char* message = "$-1\r\n";
// 							send(client_fd, message, strlen(message), 0);
// 						} else {
// 							const char* message = "*0\r\n";
// 							send(client_fd, message, strlen(message), 0);
// 						}
// 					} else {

// 						char response[1024];
// 						int offset = 0;
// 						int count = 0;

// 						if (num_args == 2) {
// 							char *popped = lists[target_idx].items[0];

// 							int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(popped), popped);
// 							free(popped);
// 							memmove(&lists[target_idx].items[0],
// 									&lists[target_idx].items[1],
// 									(lists[target_idx].size - 1) * sizeof(char *));

// 							lists[target_idx].size--;
// 							send(client_fd, response, res_len, 0);

// 						} else if (num_args == 3) {
// 							count = atoi(req_arr[2]);

// 							if (count >= lists[target_idx].size) {
// 								count = lists[target_idx].size;
// 							}

// 							offset += snprintf(response + offset, sizeof(response) - offset, "*%d\r\n", count);

// 							for (int i = 0; i < count; i++)  {
// 								char *popped = lists[target_idx].items[i];

// 								offset += snprintf(response + offset, sizeof(response) - offset, "$%zu\r\n%s\r\n", strlen(popped), popped);
// 								free(popped);
// 								lists[target_idx].items[i] = NULL;
// 							}

// 							memmove(&lists[target_idx].items[0],
// 										&lists[target_idx].items[count],
// 										(lists[target_idx].size - count) * sizeof(char *));

// 							lists[target_idx].size -= count;
// 							send(client_fd, response, offset, 0);
// 						}
// 					}
// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "LINDEX") == 0) {
// 					// args - key
// 					// check if key is valid (exists and in use)
// 					// if negative convert to positive with list[target_idx]->size + value
// 					// return the value at that index
// 					int target_idx = -1;
// 					for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 						if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0) {
// 							target_idx = i;
// 							break;
// 						}
// 					}

// 					if (target_idx == -1) {
// 						const char* message = "$-1\r\n";
// 						send(client_fd, message, strlen(message), 0);

// 					} else {
// 						int index = atoi(req_arr[2]);
// 						if (index < 0) {
// 							index = index + lists[target_idx].size;
// 						}

// 						if (index >= lists[target_idx].size || index < 0) {
// 							const char *message = "$-1\r\n";
// 							send(client_fd, message, strlen(message), 0);
// 						}

// 						char response[1024];
// 						char *val = lists[target_idx].items[index];
// 						int res_len = snprintf(response, sizeof(response), "$%zu\r\n%s\r\n", strlen(val), val);
// 						send(client_fd, response, res_len, 0);
// 					}

// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "LLEN") == 0) {

// 					int target_idx = -1;
// 					for (int i = 0; i < MAX_ENTRIES - 1; i++) {
// 						if ((lists[i].in_use == 1) && strcmp(lists[i].key, req_arr[1]) == 0) {
// 							target_idx = i;
// 							break;
// 						}
// 					}

// 					int size = 0;
// 					if (target_idx != -1) {
// 						size = lists[target_idx].size;
// 					}

// 					char response[1024];
// 					int res_len = snprintf(response, sizeof(response), ":%d\r\n", size);
// 					send(client_fd, response, res_len, 0);

// 				} else if (num_args >= 2 && strcasecmp(req_arr[0], "LRANGE") == 0) {
// 					int target_idx = -1;
// 					for (int i = 0; i < MAX_ENTRIES; i++) {
// 						if (lists[i].in_use == 1 && (strcmp(lists[i].key, req_arr[1]) == 0)) {
// 							target_idx = i;
// 							break;
// 						}
// 					}

// 					char response[1024];
// 					size_t offset = 0;

// 					if (target_idx == -1) {
// 						offset += (size_t)snprintf(response + offset, sizeof(response) - offset, "*0\r\n");
// 					} else {
// 						Stringlist target = lists[target_idx];
// 						int len = target.size;
// 						int start = atoi(req_arr[2]);
// 						int stop = atoi(req_arr[3]);

// 						// 1. Handle negative indices (e.g., -1 means the last element)
// 						if (start < 0) start = len + start;
// 						if (stop < 0) stop = len + stop;

// 						// 2. Clamp indices to valid array bounds
// 						if (start < 0) start = 0;
// 						if (stop >= len) stop = len - 1;

// 						if (len == 0 || start > stop || start >= len) {
// 							offset += snprintf(response + offset, sizeof(response) - offset, "*0\r\n");
// 						} else {
// 							int num_elements = stop - start + 1;
// 							offset += snprintf(response + offset, sizeof(response) - offset, "*%d\r\n", num_elements);

// 							for (int i = start; i <= stop; i++) {
// 								char *current_str = target.items[i];
// 								int written = snprintf(response + offset, sizeof(response) - offset, "$%zu\r\n%s\r\n", strlen(current_str), current_str);
// 								offset += (size_t)written;
// 							}
// 						}
// 					}

// 					send(client_fd, response, offset, 0);

// 				} else {
// 					const char *message = "+PONG\r\n";

// 					send(client_fd, message, strlen(message), 0);
// 				}
// 			}
// 			close(client_fd);
// 			exit(0);
// 		}

// 		close(client_fd);
// }

// 	close(server_fd);
// 	return 0;
// }
