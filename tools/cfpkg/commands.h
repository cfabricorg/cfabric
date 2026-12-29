#ifndef CFPKG_COMMANDS_H
#define CFPKG_COMMANDS_H

int cfpkg_cmd_new(int argc, char **argv);
int cfpkg_cmd_init(int argc, char **argv);
int cfpkg_cmd_import_module(int argc, char **argv, int cpan);
int cfpkg_cmd_import_swiftpm(int argc, char **argv);
int cfpkg_watch_build(int argc, char **argv);
int cfpkg_cmd_build(int argc, char **argv, const char *argv0);
int cfpkg_cmd_run(int argc, char **argv, const char *argv0);
int cfpkg_cmd_check(int argc, char **argv, const char *argv0);
int cfpkg_cmd_test(int argc, char **argv, const char *argv0);
int cfpkg_cmd_clean(int argc, char **argv);
int cfpkg_cmd_tree(int argc, char **argv);
int cfpkg_cmd_metadata(int argc, char **argv);
int cfpkg_cmd_add(int argc, char **argv);
int cfpkg_cmd_remove(int argc, char **argv);
int cfpkg_cmd_dist(int argc, char **argv);
int cfpkg_cmd_package(int argc, char **argv);
int cfpkg_cmd_install(int argc, char **argv, const char *argv0);
int cfpkg_cmd_fetch(int argc, char **argv);
int cfpkg_cmd_update(int argc, char **argv);
int cfpkg_cmd_publish(int argc, char **argv);
int cfpkg_cmd_import_cargo(int argc, char **argv);

#endif
