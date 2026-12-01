idf_component_register(SRCS "agent.c"
                       "tools.c"
                       INCLUDE_DIRS "include"
                       REQUIRES llm sensor relay net bsp app cjson task)
