import redis

rds = redis.StrictRedis(host='localhost', port=6379, db=0)
rds.set('mykey', 'myval')
print(rds.get("mykey").decode('utf-8'))

