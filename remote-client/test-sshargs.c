/* Test the arguments of SSH for remote-client.

Copyright (C) 2026 Free Software Foundation, Inc.

This file is part of GNU Emacs.

GNU Emacs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version.

GNU Emacs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.  */

/* The laws of the arguments, for a random host and listen spec:

   - Shape: the first argument is the SSH program, a null pointer ends
     the list, and the count is the number of arguments.
   - Host: "--" comes just before the host, so a host that starts with
     "-" is not an option of SSH.  Only the remote command of the
     bootstrap comes after the host.
   - Listen: the remote command with a spec is the remote command with
     no spec, with " --listen=" and the format of the spec after
     "--relay".  The command fits in RC_SSH_COMMAND_SIZE bytes.  The
     word after "--listen=" parses to the spec, so the relay gets the
     spec of the client.
   - Session: the remote command with the name of a session is the
     remote command with no name, with (remote-display-resume "NAME")
     in the place of (remote-display-start).  It fits in
     RC_SSH_COMMAND_SIZE bytes, also with a spec.
   - Name: rc_ssh_session_name_p accepts a text if and only if it has 1
     to RC_SESSION_NAME_MAX ASCII letters, digits, and "-" characters.
     Such a name has no quote, backslash, "$", "%", or space, so it is
     safe in single quotes of the shell and in a string of Lisp.
     rc_ssh_remote_command accepts the same names, and refuses each
     other text.  Each name of random_name passes.
   - Programs: the remote command with a relay program and an
     emacsclient program is the remote command with none, with each
     program in single quotes in the place of "emacs-remote-client" and
     of "emacsclient".  A program that is NULL keeps the name.  The
     command fits in RC_SSH_COMMAND_SIZE bytes, also with a spec, a
     session, and two programs of RC_SSH_PROGRAM_MAX bytes.
   - Program: rc_ssh_program_p accepts a text if and only if it has 1
     to RC_SSH_PROGRAM_MAX bytes, and no byte is a single quote, a
     control character, or DEL.  Each other byte is literal in single
     quotes of the shell, so the shell of the host runs the program
     with that name, and nothing else.  rc_ssh_remote_command accepts
     the same texts as each of the two programs, and refuses each other
     text.  A refusal writes nothing to the command.
   - Shell: for two random programs with each accepted byte, /bin/sh
     reads the word of each program in the remote command as exactly
     that program.  The word of the emacsclient program is in "$( )" in
     double quotes, as in the remote command.  The model of the
     program law has the rule of the code, so only this law shows that
     the rule is safe.  It holds for a POSIX shell, which the remote
     command needs on the host.  Each trial starts a shell, so the law
     has SHELL_TRIALS trials.

   The examples:

   - Golden: the arguments of a known host, the remote command with no
     spec, the remote command with a known spec, and the remote command
     with a known session.
   - Bytes: each byte from 1 to 255 alone, and at the start, in the
     middle, and at the end of a valid name, gives a valid name only if
     it is an ASCII letter, a digit, or "-".  Names of exactly 0, 1,
     RC_SESSION_NAME_MAX, and RC_SESSION_NAME_MAX + 1 characters.
   - Program golden: the remote command with two known programs, one
     with a space and a "$".
   - Program bytes: each byte from 1 to 255 alone, and at the start, in
     the middle, and at the end of a valid program, gives a valid
     program only if the program law accepts the byte.  Programs of
     exactly 0, 1, RC_SSH_PROGRAM_MAX, and RC_SSH_PROGRAM_MAX + 1
     bytes.

   The program runs TRIALS trials of each law from a seed that it gets
   from the clock.  With one argument, it runs the trial of that seed
   only.  */

#include <config.h>

#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "listenspec.h"
#include "sshargs.h"

enum { TRIALS = 1000, SHELL_TRIALS = 100 };

/* The remote command with no spec.  */
#define BASE_COMMAND \
  "emacs-remote-client --relay \"$(emacsclient --eval " \
  "'(remote-display-start)' | tr -d '\"')\""

/* A random case: a host and a listen spec.  */
struct ssh_case
{
  char host[24];
  struct rc_listen_spec spec;
};

static const char *run_trial (uint64_t);
static bool remote_command (const struct rc_listen_spec *, const char *,
			    char *);
static bool shape_law (uint64_t *);
static bool host_law (uint64_t *);
static bool listen_law (uint64_t *);
static bool session_law (uint64_t *);
static bool name_law (uint64_t *);
static void random_name (uint64_t *, char *);
static bool name_model (const char *);
static bool name_accepted_p (const char *);
static bool bytes_example (void);
static bool programs_law (uint64_t *);
static bool replace_word (const char *, const char *, const char *, char *,
			  size_t);
static bool program_law (uint64_t *);
static void random_program (uint64_t *, char *, size_t);
static bool program_model (const char *);
static bool program_accepted_p (const char *);
static bool shell_law (uint64_t *);
static void random_accepted_program (uint64_t *, char *);
static bool shell_prints (const char *, const char *);
static bool program_golden_example (void);
static bool program_bytes_example (void);
static bool golden_example (void);
static bool same_args (const char *const *, const char *const *);
static struct ssh_case random_case (uint64_t *);
static void random_word (uint64_t *, char *, size_t);
static int argument_count (const char *const *);
static int index_of (const char *const *, const char *);
static uint64_t random_below (uint64_t *, uint64_t);
static uint64_t random_next (uint64_t *);

/* A law and its name.  */
static const struct
{
  const char *name;
  bool (*check) (uint64_t *);
} laws[] =
  {
    { "shape", shape_law },
    { "host", host_law },
    { "listen", listen_law },
    { "session", session_law },
    { "name", name_law },
    { "programs", programs_law },
    { "program", program_law },
  };

int
main (int argc, char **argv)
{
  if (!golden_example () || !bytes_example ()
      || !program_golden_example () || !program_bytes_example ())
    {
      fprintf (stderr, "test-sshargs: the golden or the bytes example "
	       "failed\n");
      return 1;
    }
  if (argc == 2)
    {
      uint64_t seed = strtoull (argv[1], NULL, 10), state = seed;
      return run_trial (seed) || !shell_law (&state) ? 1 : 0;
    }
  uint64_t base = ((uint64_t) time (NULL) << 20 ^ getpid ()) * TRIALS;
  for (int trial = 0; trial < TRIALS; trial++)
    {
      const char *failed = run_trial (base + trial);
      if (failed)
	{
	  fprintf (stderr,
		   "test-sshargs: the %s law failed with seed %llu\n",
		   failed, (unsigned long long) (base + trial));
	  return 1;
	}
    }
  for (int trial = 0; trial < SHELL_TRIALS; trial++)
    {
      uint64_t state = base + trial;
      if (!shell_law (&state))
	{
	  fprintf (stderr,
		   "test-sshargs: the shell law failed with seed %llu\n",
		   (unsigned long long) (base + trial));
	  return 1;
	}
    }
  printf ("test-sshargs: %d trials passed\n", TRIALS);
  return 0;
}

/* Run the trial of SEED: one case of each law.  Return the name of the
   first law that fails, or NULL if each law passes.  */
static const char *
run_trial (uint64_t seed)
{
  uint64_t state = seed;
  for (size_t i = 0; i < sizeof laws / sizeof *laws; i++)
    if (!laws[i].check (&state))
      return laws[i].name;
  return NULL;
}

/* The shape law, for a random case of STATE.  */
static bool
shape_law (uint64_t *state)
{
  struct ssh_case c = random_case (state);
  const char *args[RC_SSH_ARGS_SIZE];
  char command[RC_SSH_COMMAND_SIZE];
  remote_command (&c.spec, NULL, command);
  int count = rc_ssh_bootstrap_args ("ssh-x", c.host, command, args);
  if (count != argument_count (args) || count >= RC_SSH_ARGS_SIZE
      || strcmp (args[0], "ssh-x") != 0)
    return false;
  count = rc_ssh_config_args ("ssh-x", c.host, args);
  return (count == argument_count (args) && count < RC_SSH_ARGS_SIZE
	  && strcmp (args[0], "ssh-x") == 0);
}

/* The host law, for a random case of STATE.  */
static bool
host_law (uint64_t *state)
{
  struct ssh_case c = random_case (state);
  const char *args[RC_SSH_ARGS_SIZE];
  char command[RC_SSH_COMMAND_SIZE];
  remote_command (random_below (state, 2) ? &c.spec : NULL, NULL, command);
  int count = rc_ssh_bootstrap_args ("ssh", c.host, command, args);
  if (strcmp (args[count - 3], "--") != 0
      || strcmp (args[count - 2], c.host) != 0
      || strcmp (args[count - 1], command) != 0
      || index_of (args, "--") != count - 3)
    return false;
  count = rc_ssh_config_args ("ssh", c.host, args);
  return (strcmp (args[count - 2], "--") == 0
	  && strcmp (args[count - 1], c.host) == 0
	  && index_of (args, "--") == count - 2);
}

/* The listen law, for a random case of STATE.  */
static bool
listen_law (uint64_t *state)
{
  struct ssh_case c = random_case (state);
  char command[RC_SSH_COMMAND_SIZE + 1], plain[RC_SSH_COMMAND_SIZE];
  char format[RC_LISTEN_TEXT_SIZE], expected[2 * RC_SSH_COMMAND_SIZE];
  memset (command, 'x', sizeof command);
  remote_command (&c.spec, NULL, command);
  remote_command (NULL, NULL, plain);
  rc_listen_spec_format (&c.spec, format);
  static const char relay[] = "--relay";
  const char *after = strstr (plain, relay);
  if (!after || command[RC_SSH_COMMAND_SIZE] != 'x')
    return false;
  after += sizeof relay - 1;
  snprintf (expected, sizeof expected, "%.*s --listen=%s%s",
	    (int) (after - plain), plain, format, after);
  const char *word = strstr (command, "--listen=");
  char text[RC_SSH_COMMAND_SIZE];
  struct rc_listen_spec parsed;
  if (!word)
    return false;
  word += sizeof "--listen=" - 1;
  snprintf (text, sizeof text, "%.*s", (int) strcspn (word, " "), word);
  return strcmp (command, expected) == 0
    && rc_listen_spec_parse (text, &parsed)
    && parsed.family == c.spec.family && parsed.low == c.spec.low
    && parsed.high == c.spec.high
    && memcmp (&parsed.address, &c.spec.address,
	       c.spec.family == AF_INET ? sizeof parsed.address.v4
	       : sizeof parsed.address.v6) == 0;
}

/* The session law, for a random case of STATE.  */
static bool
session_law (uint64_t *state)
{
  struct ssh_case c = random_case (state);
  char name[RC_SESSION_NAME_MAX + 1];
  random_name (state, name);
  bool with_spec = random_below (state, 2);
  char command[RC_SSH_COMMAND_SIZE + 1], plain[RC_SSH_COMMAND_SIZE];
  char expected[2 * RC_SSH_COMMAND_SIZE];
  memset (command, 'x', sizeof command);
  if (!rc_ssh_session_name_p (name)
      || !remote_command (with_spec ? &c.spec : NULL, name, command))
    return false;
  remote_command (with_spec ? &c.spec : NULL, NULL, plain);
  static const char start[] = "(remote-display-start)";
  const char *at = strstr (plain, start);
  if (!at || command[RC_SSH_COMMAND_SIZE] != 'x')
    return false;
  snprintf (expected, sizeof expected, "%.*s(remote-display-resume \"%s\")%s",
	    (int) (at - plain), plain, name, at + sizeof start - 1);
  return strcmp (command, expected) == 0;
}

/* The name law, for a random text of STATE.  Most bytes of the text
   are valid, so some texts are names; the others are random bytes from
   1 to 255.  The text can be longer than a name.  */
static bool
name_law (uint64_t *state)
{
  char text[RC_SESSION_NAME_MAX + 8];
  size_t length = random_below (state, sizeof text);
  random_name (state, text);
  size_t valid_length = strlen (text);
  for (size_t i = 0; i < length; i++)
    if (i >= valid_length || random_below (state, 8) == 0)
      text[i] = 1 + random_below (state, 255);
  text[length] = 0;
  return name_accepted_p (text) == name_model (text);
}

/* Return true if TEXT is a name of a session, by the definition of the
   name law and not by the code of the program.  */
static bool
name_model (const char *text)
{
  size_t length = strlen (text);
  if (length < 1 || length > RC_SESSION_NAME_MAX)
    return false;
  for (size_t i = 0; i < length; i++)
    {
      unsigned char c = text[i];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
	    || (c >= '0' && c <= '9') || c == '-'))
	return false;
    }
  return true;
}

/* Return true if rc_ssh_session_name_p accepts TEXT, and also
   rc_ssh_remote_command; return false if both refuse it.  Return the
   opposite of the predicate if the two do not agree, so the law
   fails.  */
static bool
name_accepted_p (const char *text)
{
  char command[RC_SSH_COMMAND_SIZE];
  bool name = rc_ssh_session_name_p (text);
  return remote_command (NULL, text, command) == name ? name : !name;
}

/* The bytes example.  */
static bool
bytes_example (void)
{
  for (int byte = 1; byte < 256; byte++)
    {
      char alone[2] = { byte, 0 };
      char first[] = "Xab", middle[] = "aXb", last[] = "abX";
      first[0] = middle[1] = last[2] = byte;
      if (name_accepted_p (alone) != name_model (alone)
	  || name_accepted_p (first) != name_model (first)
	  || name_accepted_p (middle) != name_model (middle)
	  || name_accepted_p (last) != name_model (last))
	return false;
    }
  char text[RC_SESSION_NAME_MAX + 2];
  static const size_t lengths[] = { 0, 1, RC_SESSION_NAME_MAX,
				    RC_SESSION_NAME_MAX + 1 };
  for (size_t i = 0; i < sizeof lengths / sizeof *lengths; i++)
    {
      memset (text, 'r', lengths[i]);
      text[lengths[i]] = 0;
      if (name_accepted_p (text) != (lengths[i] >= 1
				     && lengths[i] <= RC_SESSION_NAME_MAX))
	return false;
    }
  return true;
}

/* The programs law, for a random case of STATE.  Each program is
   NULL, a short program, or a program of RC_SSH_PROGRAM_MAX bytes.  */
static bool
programs_law (uint64_t *state)
{
  struct ssh_case c = random_case (state);
  char name[RC_SESSION_NAME_MAX + 1];
  char relay[RC_SSH_PROGRAM_MAX + 1], client[RC_SSH_PROGRAM_MAX + 1];
  random_name (state, name);
  random_program (state, relay, sizeof relay);
  random_program (state, client, sizeof client);
  struct rc_ssh_remote remote =
    { .spec = random_below (state, 2) ? &c.spec : NULL,
      .session = random_below (state, 2) ? name : NULL,
      .relay = random_below (state, 4) ? relay : NULL,
      .emacsclient = random_below (state, 4) ? client : NULL };
  struct rc_ssh_remote plain_remote = remote;
  plain_remote.relay = plain_remote.emacsclient = NULL;
  char command[RC_SSH_COMMAND_SIZE + 1], plain[RC_SSH_COMMAND_SIZE];
  char with_relay[2 * RC_SSH_COMMAND_SIZE], expected[2 * RC_SSH_COMMAND_SIZE];
  memset (command, 'x', sizeof command);
  if (!rc_ssh_remote_command (&remote, command)
      || !rc_ssh_remote_command (&plain_remote, plain)
      || command[RC_SSH_COMMAND_SIZE] != 'x')
    return false;
  return (replace_word (plain, "emacs-remote-client", remote.relay,
			with_relay, sizeof with_relay)
	  && replace_word (with_relay, "$(emacsclient", remote.emacsclient,
			   expected, sizeof expected)
	  && strcmp (command, expected) == 0);
}

/* Copy TEXT to RESULT of SIZE bytes, with PROGRAM in single quotes in
   the place of the name at the end of the first WORD.  The name is the
   part of WORD after its "$(", if it has one.  With PROGRAM NULL, copy
   TEXT.  Return false if TEXT does not have WORD.  */
static bool
replace_word (const char *text, const char *word, const char *program,
	      char *result, size_t size)
{
  const char *at = strstr (text, word);
  if (!at)
    return false;
  const char *name = strncmp (word, "$(", 2) == 0 ? at + 2 : at;
  if (!program)
    snprintf (result, size, "%s", text);
  else
    snprintf (result, size, "%.*s'%s'%s", (int) (name - text), text,
	      program, at + strlen (word));
  return true;
}

/* The program law, for a random text of STATE.  Most bytes of the text
   are valid, so some texts are programs; the others are random bytes
   from 1 to 255.  The text can be longer than a program.  */
static bool
program_law (uint64_t *state)
{
  char text[RC_SSH_PROGRAM_MAX + 8];
  random_program (state, text, RC_SSH_PROGRAM_MAX + 1);
  size_t valid_length = strlen (text);
  size_t length = (random_below (state, 2) ? valid_length
		   : random_below (state, sizeof text));
  for (size_t i = 0; i < length; i++)
    if (i >= valid_length || random_below (state, 64) == 0)
      text[i] = 1 + random_below (state, 255);
  text[length] = 0;
  return program_accepted_p (text) == program_model (text);
}

/* Put a random valid program of STATE in PROGRAM of SIZE bytes: 1 to
   SIZE - 1 bytes, and often the most.  The bytes include the
   characters that are special in a shell outside single quotes.  */
static void
random_program (uint64_t *state, char *program, size_t size)
{
  static const char alphabet[]
    = "abcxyzABC0189/._- $\"`\\;&|<>(){}*?~#!%=\xc3\xa9";
  size_t length = (random_below (state, 4) == 0 ? size - 1
		   : 1 + random_below (state, size - 1));
  for (size_t i = 0; i < length; i++)
    program[i] = alphabet[random_below (state, sizeof alphabet - 1)];
  program[length] = 0;
}

/* Return true if TEXT is a program, by the definition of the program
   law and not by the code of the program.  */
static bool
program_model (const char *text)
{
  size_t length = strlen (text);
  if (length < 1 || length > RC_SSH_PROGRAM_MAX)
    return false;
  for (size_t i = 0; i < length; i++)
    {
      unsigned char c = text[i];
      if (c == '\'' || c < 0x20 || c == 0x7f)
	return false;
    }
  return true;
}

/* Return true if rc_ssh_program_p accepts TEXT, and also
   rc_ssh_remote_command for each of the two programs; return false if
   all refuse it.  Return the opposite of the predicate if they do not
   agree, so the law fails.  */
static bool
program_accepted_p (const char *text)
{
  char command[RC_SSH_COMMAND_SIZE], unchanged[RC_SSH_COMMAND_SIZE];
  memset (command, 'x', sizeof command);
  memset (unchanged, 'x', sizeof unchanged);
  bool program = rc_ssh_program_p (text);
  struct rc_ssh_remote relay = { .relay = text };
  struct rc_ssh_remote client = { .emacsclient = text };
  bool agree = (rc_ssh_remote_command (&relay, command) == program
		&& rc_ssh_remote_command (&client, command) == program
		&& (program
		    || memcmp (command, unchanged, sizeof command) == 0));
  return agree ? program : !program;
}

/* The shell law, for two random programs of STATE.  The words are at
   known offsets of the command, because a program can have the text
   of the other parts of the command.  */
static bool
shell_law (uint64_t *state)
{
  char relay[RC_SSH_PROGRAM_MAX + 1], client[RC_SSH_PROGRAM_MAX + 1];
  random_accepted_program (state, relay);
  random_accepted_program (state, client);
  struct rc_ssh_remote remote = { .relay = relay, .emacsclient = client };
  char command[RC_SSH_COMMAND_SIZE];
  if (!rc_ssh_remote_command (&remote, command))
    return false;
  static const char between[] = " --relay \"$(";
  int relay_size = strlen (relay) + 2, client_size = strlen (client) + 2;
  const char *client_word = command + relay_size + sizeof between - 1;
  if (strncmp (command + relay_size, between, sizeof between - 1) != 0)
    return false;
  char script[RC_SSH_COMMAND_SIZE + 64];
  snprintf (script, sizeof script, "printf '%%s' %.*s", relay_size, command);
  if (!shell_prints (script, relay))
    return false;
  snprintf (script, sizeof script, "printf '%%s' \"$(printf '%%s' %.*s)\"",
	    client_size, client_word);
  return shell_prints (script, client);
}

/* Put a random program of STATE in PROGRAM of RC_SSH_PROGRAM_MAX + 1
   bytes.  Each byte that rc_ssh_program_p accepts can occur: the bytes
   from 0x20 to 0xff, without the single quote and DEL.  One program in
   four has the most bytes.  */
static void
random_accepted_program (uint64_t *state, char *program)
{
  size_t length = (random_below (state, 4) == 0 ? RC_SSH_PROGRAM_MAX
		   : 1 + random_below (state, RC_SSH_PROGRAM_MAX));
  for (size_t i = 0; i < length; i++)
    {
      unsigned char byte;
      do
	byte = 0x20 + random_below (state, 0x100 - 0x20);
      while (byte == '\'' || byte == 0x7f);
      program[i] = byte;
    }
  program[length] = 0;
}

/* Return true if /bin/sh runs SCRIPT with success, and SCRIPT prints
   exactly TEXT.  */
static bool
shell_prints (const char *script, const char *text)
{
  char output[2 * RC_SSH_PROGRAM_MAX];
  FILE *shell = popen (script, "r");
  if (!shell)
    return false;
  size_t size = fread (output, 1, sizeof output - 1, shell);
  output[size] = 0;
  return pclose (shell) == 0 && strcmp (output, text) == 0;
}

/* The program golden example.  */
static bool
program_golden_example (void)
{
  char command[RC_SSH_COMMAND_SIZE];
  struct rc_ssh_remote remote =
    { .relay = "/opt/my $emacs/bin/emacs-remote-client",
      .emacsclient = "/opt/emacs/bin/emacsclient" };
  return (rc_ssh_remote_command (&remote, command)
	  && strcmp (command,
		     "'/opt/my $emacs/bin/emacs-remote-client' --relay "
		     "\"$('/opt/emacs/bin/emacsclient' --eval "
		     "'(remote-display-start)' | tr -d '\"')\"") == 0);
}

/* The program bytes example.  */
static bool
program_bytes_example (void)
{
  for (int byte = 1; byte < 256; byte++)
    {
      char alone[2] = { byte, 0 };
      char first[] = "Xab", middle[] = "aXb", last[] = "abX";
      first[0] = middle[1] = last[2] = byte;
      if (program_accepted_p (alone) != program_model (alone)
	  || program_accepted_p (first) != program_model (first)
	  || program_accepted_p (middle) != program_model (middle)
	  || program_accepted_p (last) != program_model (last))
	return false;
    }
  char text[RC_SSH_PROGRAM_MAX + 2];
  static const size_t lengths[] = { 0, 1, RC_SSH_PROGRAM_MAX,
				    RC_SSH_PROGRAM_MAX + 1 };
  for (size_t i = 0; i < sizeof lengths / sizeof *lengths; i++)
    {
      memset (text, 'p', lengths[i]);
      text[lengths[i]] = 0;
      if (program_accepted_p (text) != (lengths[i] >= 1
					&& lengths[i] <= RC_SSH_PROGRAM_MAX))
	return false;
    }
  return true;
}

/* Put a random valid name of a session of STATE in NAME.  */
static void
random_name (uint64_t *state, char *name)
{
  static const char alphabet[]
    = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
  size_t length = 1 + random_below (state, RC_SESSION_NAME_MAX);
  for (size_t i = 0; i < length; i++)
    name[i] = alphabet[random_below (state, sizeof alphabet - 1)];
  name[length] = 0;
}

/* The example of known arguments.  */
static bool
golden_example (void)
{
  static const char *const bootstrap[] =
    { "ssh", "--", "work", BASE_COMMAND, NULL };
  static const char *const config[] = { "ssh", "-G", "--", "work", NULL };
  const char *args[RC_SSH_ARGS_SIZE];
  char command[RC_SSH_COMMAND_SIZE];
  remote_command (NULL, NULL, command);
  if (strcmp (command, BASE_COMMAND) != 0
      || rc_ssh_bootstrap_args ("ssh", "work", command, args) != 4
      || !same_args (args, bootstrap)
      || rc_ssh_config_args ("ssh", "work", args) != 4
      || !same_args (args, config))
    return false;
  struct rc_listen_spec spec = { .family = AF_INET, .low = 60001,
				 .high = 60010 };
  inet_pton (AF_INET, "10.0.0.200", &spec.address.v4);
  remote_command (&spec, NULL, command);
  if (strcmp (command,
	      "emacs-remote-client --relay --listen=10.0.0.200:60001-60010 "
	      "\"$(emacsclient --eval '(remote-display-start)' "
	      "| tr -d '\"')\"") != 0)
    return false;
  remote_command (NULL, "remote-2", command);
  return strcmp (command,
		 "emacs-remote-client --relay "
		 "\"$(emacsclient --eval '(remote-display-resume \"remote-2\")' "
		 "| tr -d '\"')\"") == 0;
}

/* Write the remote command of SPEC and SESSION to COMMAND, as
   rc_ssh_remote_command does, and return its value.  */
static bool
remote_command (const struct rc_listen_spec *spec, const char *session,
		char *command)
{
  struct rc_ssh_remote remote = { .spec = spec, .session = session };
  return rc_ssh_remote_command (&remote, command);
}

/* Return true if the argument lists A and B are equal.  */
static bool
same_args (const char *const *a, const char *const *b)
{
  int i = 0;
  for (; a[i] && b[i]; i++)
    if (strcmp (a[i], b[i]) != 0)
      return false;
  return !a[i] && !b[i];
}

/* Return a random case of STATE.  Some hosts start with "-".  The
   spec has the longest IPv6 address or a random IPv4 address.  */
static struct ssh_case
random_case (uint64_t *state)
{
  struct ssh_case c;
  random_word (state, c.host, 1 + random_below (state, sizeof c.host - 1));
  if (random_below (state, 4) == 0)
    c.host[0] = '-';
  memset (&c.spec, 0, sizeof c.spec);
  if (random_below (state, 2) == 0)
    {
      c.spec.family = AF_INET;
      uint32_t bits = random_next (state);
      memcpy (&c.spec.address.v4, &bits, sizeof bits);
    }
  else
    {
      c.spec.family = AF_INET6;
      inet_pton (AF_INET6, "ffff:ffff:ffff:ffff:ffff:ffff:255.255.255.255",
		 &c.spec.address.v6);
    }
  c.spec.low = 1 + random_below (state, 65535);
  c.spec.high = c.spec.low + random_below (state, 65536 - c.spec.low);
  return c;
}

/* Put a random word of STATE with LENGTH - 1 letters in WORD.  */
static void
random_word (uint64_t *state, char *word, size_t length)
{
  for (size_t i = 0; i + 1 < length; i++)
    word[i] = "abcdefghijklmnopqrstuvwxyz0123456789.-_"
      [random_below (state, 39)];
  word[length - 1] = 0;
  if (length == 1)
    {
      word[0] = 'h';
      word[1] = 0;
    }
}

/* Return the number of arguments before the null pointer of ARGS.  */
static int
argument_count (const char *const *args)
{
  int count = 0;
  while (args[count])
    count++;
  return count;
}

/* Return the index of the first argument of ARGS that is TEXT, or -1.  */
static int
index_of (const char *const *args, const char *text)
{
  for (int i = 0; args[i]; i++)
    if (strcmp (args[i], text) == 0)
      return i;
  return -1;
}

/* Return a random number from 0 to LIMIT - 1.  */
static uint64_t
random_below (uint64_t *state, uint64_t limit)
{
  return random_next (state) % limit;
}

/* Return the next number of the generator splitmix64.  */
static uint64_t
random_next (uint64_t *state)
{
  uint64_t z = (*state += 0x9e3779b97f4a7c15);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9;
  z = (z ^ (z >> 27)) * 0x94d049bb133111eb;
  return z ^ (z >> 31);
}
