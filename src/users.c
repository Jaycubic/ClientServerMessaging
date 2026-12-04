//Server Threads:
//Reader Thread (listens to what the user types and executes commands)
//Writer Thread (takes outgoing messages from a personal queue called an outbox and sends them over the network
//Client Threads: one watches your keyboard so you can type, and the other watches the network so incoming messages pop up on your screen immediately

////READS THE USERS IN USERS.TXT AND REMEMBERS WHO IS ALLOWED TO LOGIN
#include "users.h"

//> isalnum, isspace.
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "protocol.h"

//> Maximum number of valid users.
#define MAX_USERS 256

//> The list, loaded once at startup.
static char names[MAX_USERS][MAX_USERNAME + 1];
//> How many were loaded.
static int  nusers;

//> Check the shape of a name.
int users_name_wellformed(const char *name)
{
    size_t n = strlen(name);
    //> Not empty and not too long.
    if (n == 0 || n > MAX_USERNAME)
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        //> Only letters, digits, _ - and .
        if (!(isalnum(c) || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}

//> Load the file.
int users_load(const char *path)  //checks the users in the user.text and if valid, save them in array
{
    //> Open for reading.
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    nusers = 0;
    char line[256];
    //> Read each line.
    while (fgets(line, sizeof line, f) && nusers < MAX_USERS) {
        //> Remove the line ending.
        line[strcspn(line, "\r\n")] = '\0';
        char *p = line;
        //> Skip leading spaces.
        while (isspace((unsigned char)*p))
            p++;
        size_t n = strlen(p);
        //> Remove trailing spaces.
        while (n > 0 && isspace((unsigned char)p[n - 1]))
            p[--n] = '\0';
        //> Skip blank lines, comments and bad names.
        if (n == 0 || *p == '#' || !users_name_wellformed(p))
            continue;
        //> Add to the list.
        snprintf(names[nusers++], sizeof names[0], "%s", p);
    }
    fclose(f);
    return nusers;
}

//> Search the list.
int users_is_valid(const char *name)  //checks if the user exists
{
    for (int i = 0; i < nusers; i++)
        if (strcmp(names[i], name) == 0)
            return 1;
    return 0;
}

//> Return the count.
int users_count(void)
{
    return nusers;
}
