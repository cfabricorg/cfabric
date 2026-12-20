const payload = '{"id":42,"name":"item","values":[1,2,3,4,5,6,7,8],"meta":{"active":true,"score":3.5}}';

function process(rounds: number): string {
    let last = "";
    for (let i = 0; i < rounds; i++) {
        const obj = JSON.parse(payload);
        const values: number[] = obj.values;
        let total = 0;
        for (let j = 0; j < values.length; j++) total += values[j];
        last = JSON.stringify({
            id: obj.id + i,
            name: obj.name,
            total,
            active: obj.meta.active,
        });
    }
    return last;
}

console.log(process(60000));
