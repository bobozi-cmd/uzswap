#!/bin/bash
JAVA_HOME=/usr/lib/jvm/java-8-openjdk-amd64
WORK_DIR=/home/zwb/Documents
SPARK_HOME=$WORK_DIR/spark-3.3.1-bin-hadoop3-scala2.13
PATH=$PATH:$SPARK_HOME/bin
SCALA_HOME=$SCALA_HOME
JAVA_HOME=$JAVA_HOME
SPARK_MASTER_HOST=127.0.0.1
SPARK_MASTER_PORT=7070
LD_PRELOAD=/home/zwb/Documents/Proj_uzswap/uzswap/libuzsmalloc.so $SPARK_HOME/bin/run-example --driver-memory 4G SparkPageRank $WORK_DIR/web-Google.txt
# $SPARK_HOME/bin/run-example --driver-memory 4G SparkPageRank $WORK_DIR/web-Google.txt+