##########################################################################
#
#                foreign-data wrapper for Redis
#
# Copyright (c) 2011 - 2025, PostgreSQL Global Development Group
#
# This software is released under the PostgreSQL Licence
#
# Authors: Dave Page <dpage@pgadmin.org>
#          Andrew Dunstan <andrew@dunslane.net>
#
# IDENTIFICATION
#                 redis_fdw/Makefile
# 
##########################################################################

MODULE_big = redis_fdw
OBJS = redis_fdw.o

EXTENSION = redis_fdw
DATA = redis_fdw--1.0.sql redis_fdw--2.0.sql redis_fdw--2.1.sql \
       redis_fdw--1.0--2.0.sql redis_fdw--2.0--2.1.sql

ifndef REGRESS
REGRESS = scalar hash set list zset geo validation connection joins_and_cursors commands version oom encodings
# encodings_mule is added below, once PGXS has said which server this is
default_regress = yes
endif
REGRESS_OPTS = --inputdir=test --outputdir=test \
      --load-extension=hstore \
	  --load-extension=$(EXTENSION)

SHLIB_LINK += -lhiredis

USE_PGXS = 1

ifeq ($(USE_PGXS),1)
PG_CONFIG = pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
else
subdir = contrib/redis_fdw
top_builddir = ../..
include $(top_builddir)/src/Makefile.global
include $(top_srcdir)/contrib/contrib-global.mk
endif

# we put all the tests in a test subdir, but pgxs expects us not to, darn it
override pg_regress_clean_files = test/results/ test/regression.diffs test/regression.out tmp_check/ log/

# encodings_mule needs a MULE_INTERNAL database, and PostgreSQL 19 removed
# that encoding
ifdef default_regress
ifeq ($(shell test $(MAJORVERSION) -lt 19 && echo yes),yes)
REGRESS += encodings_mule
endif
endif
