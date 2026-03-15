SRC_DIR := src
OBJ_DIR := obj

LEX_C   := $(SRC_DIR)/lex.yy.c
YACC_C  := $(SRC_DIR)/y.tab.c
YACC_H  := $(SRC_DIR)/y.tab.h

ICWS_OBJ := $(OBJ_DIR)/y.tab.o    \
            $(OBJ_DIR)/lex.yy.o   \
            $(OBJ_DIR)/parse.o    \
            $(OBJ_DIR)/queue.o    \
            $(OBJ_DIR)/icws.o

SAMPLE_OBJ := $(OBJ_DIR)/y.tab.o  \
              $(OBJ_DIR)/lex.yy.o  \
              $(OBJ_DIR)/parse.o   \
              $(OBJ_DIR)/sample_parse.o

CC       := gcc
CPPFLAGS :=
CFLAGS   := -g -Wall -Wno-unused-function
LDFLAGS  := -lpthread

default: all
all: $(YACC_C) $(LEX_C) icws sample_parse

icws: $(ICWS_OBJ)
	$(CC) $(ICWS_OBJ) -o icws $(LDFLAGS)

sample_parse: $(SAMPLE_OBJ)
	$(CC) $(SAMPLE_OBJ) -o sample_parse

$(LEX_C): $(SRC_DIR)/lexer.l
	flex -o $@ $^

$(YACC_C): $(SRC_DIR)/parser.y
	yacc -Wno-yacc -d $^
	mv y.tab.c $@
	mv y.tab.h $(YACC_H)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c | $(OBJ_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

$(OBJ_DIR):
	mkdir -p $@

clean:
	$(RM) $(ICWS_OBJ) $(SAMPLE_OBJ) icws sample_parse
	$(RM) $(LEX_C) $(YACC_C) $(YACC_H)
	$(RM) -r $(OBJ_DIR)